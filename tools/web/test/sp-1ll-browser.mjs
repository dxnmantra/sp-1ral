// SPDX-License-Identifier: Apache-2.0
// Headless smoke test of the sp-1ll page (tools/web/sp-1ll/): it loads with no console errors, a
// 44.1 kHz click-track WAV picked through the file input is decoded, resampled to 48 kHz and run
// through detection in the worker (bpm within 1 %), the overrides move the values, the device tuning
// section shows every field and says why an edit would be refused, all rendered UI
// text is lowercase, no alert/confirm/prompt. Never opens a window: --headless=new, CDP over
// --remote-debugging-pipe. No chromium/chrome = skip (FAIL under CI=true).
// The folder queue: a 10-song folder (stem folders, prefixed stems, loose mixes, one that won't
// decode) picked through the folder input uploads unattended to the installer's real C core (fake
// card) over a stand-in Web Serial port bridged through this test's server; picked again, it is skipped.
// The rack: its meter equals chains.mjs admit() for the loaded song, a module's on-at-start toggle is in
// the header of the song it uploads, as are a macro preset, the mono switches (byte 197) and a bake (the node out of
// the record, its cycles free on the meter); lo-fi per stem, the upload's row sets all; a busy refusal shows on the module and the meter, no horizontal
// overflow at 1440 / 1280 / 1100. The faders move under the pointer with no stem (nothing written) and set a
// stem's trim with one. The panels: no native select or file input shows, each is drawn as the rack's controls
// (lit selectors / readout + lit menu / key / knob; no -/+ stepper anywhere), and every control the page had is still
// reachable. The lit menus: the song key by keyboard, a module's type menu (costs and refusals as admit() has them,
// take out, position), the split notch, the preset menu, the macro target editor (its record in the upload).
// The view: simple by default and the advanced containers not displayed, advanced shows them and survives a reload (the
// checks then run in advanced); a pan set in advanced is in the song uploaded from simple; a warning in a hidden
// container lights the key by the switch, which opens advanced.
// The preview: play runs the engine in the AudioWorklet (blocks and position move, the live cycle model and the output
// level show), the faders and keys go live, a knob's chain reaches the engine as a new header, stop stops it.
// The summary: its cards for the loaded song, the processor check's result on the plate, a set setting followed.
//   node tools/web/test/sp-1ll-browser.mjs
import { spawn, execFileSync } from "node:child_process";
import fs from "node:fs";
import http from "node:http";
import os from "node:os";
import path from "node:path";
import assert from "node:assert/strict";
import { fileURLToPath } from "node:url";
import * as TUNE from "../sp-1ll/tune.mjs";
import * as C from "../sp-1ll/chains.mjs";
import * as G from "../sp-1ll/song.mjs";
import * as ME from "../sp-1ll/macedit.mjs";

// per-stem lo-fi (songCost / admit / packSong take lofi as an array of 4) is the firmware side's format: until it is
// in, songCost of an array is NaN and the mixed-lo-fi checks skip
const WEB = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const has = (b) => { try { execFileSync("which", [b], { stdio: "ignore" }); return true; } catch { return false; } };
const BIN = ["chromium", "google-chrome-stable", "google-chrome", "chromium-browser"].find(has);
if (!BIN) {
  console.log("skip: no chromium or google-chrome on PATH (headless)");
  process.exit(process.env.CI === "true" ? 1 : 0);
}

// the installer's C core on a fake card, its bytes over /dev/read and /dev/write (the page's stand-in port)
const REPO = path.resolve(WEB, "../..");
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "sprl-sp1ll-b-"));
const HOST = execFileSync("sh", [path.join(REPO, "apps/installer/tests/run.sh"), "--host", tmp], { encoding: "utf8" }).trim();
const dev = spawn(HOST, [path.join(tmp, "card.state")], { stdio: ["pipe", "pipe", "ignore"] });
const devOut = [], devWait = [];
dev.stdout.on("data", (d) => { devOut.push(d); while (devWait.length) devWait.shift()(); });
dev.stdin.on("error", () => {});
function devRoute(req, res) {
  if (req.url === "/dev/write") {
    const parts = [];
    req.on("data", (d) => parts.push(d));
    req.on("end", () => dev.stdin.write(Buffer.concat(parts), () => res.writeHead(200).end()));
    return true;
  }
  if (req.url === "/dev/read") {
    let sent = false;
    const send = () => { if (sent) return; sent = true; res.writeHead(200, { "content-type": "application/octet-stream" }).end(Buffer.concat(devOut.splice(0))); };
    if (devOut.length) send(); else { setTimeout(send, 300); devWait.push(send); }
    return true;
  }
  return false;
}

const MIME = { ".html": "text/html", ".mjs": "text/javascript", ".js": "text/javascript", ".css": "text/css", ".json": "application/json",
  ".svg": "image/svg+xml", ".woff2": "font/woff2" };
const server = http.createServer((req, res) => {
  if (devRoute(req, res)) return;
  let f = path.join(WEB, decodeURIComponent(new URL(req.url, "http://x").pathname));
  if (fs.existsSync(f) && fs.statSync(f).isDirectory()) f = path.join(f, "index.html");
  if (req.method !== "GET" || !f.startsWith(WEB) || !fs.existsSync(f)) return res.writeHead(404).end();
  res.writeHead(200, { "content-type": MIME[path.extname(f)] || "application/octet-stream" });
  fs.createReadStream(f).pipe(res);
});
await new Promise((r) => server.listen(0, "127.0.0.1", r));

// 44.1 kHz mono 16-bit wavs: a click track at `bpm` (0 = a 220 hz tone)
const SR = 44100, BPM = 117;
function wavOf(file, secs, bpm) {
  const n = SR * secs, pcm = Buffer.alloc(2 * n);
  if (bpm) for (let t = 0.2; t < secs - 0.1; t += 60 / bpm) {
    const s = Math.round(t * SR);
    for (let k = 0; k < 2000 && s + k < n; k++) pcm.writeInt16LE(Math.round(16000 * Math.exp(-k / 280) * Math.sin(2 * Math.PI * 2500 * k / SR)), 2 * (s + k));
  } else for (let i = 0; i < n; i++) pcm.writeInt16LE(Math.round(9000 * Math.sin(2 * Math.PI * 220 * i / SR)), 2 * i);
  const hdr = Buffer.alloc(44);
  hdr.write("RIFF", 0); hdr.writeUInt32LE(36 + pcm.length, 4); hdr.write("WAVEfmt ", 8); hdr.writeUInt32LE(16, 16);
  hdr.writeUInt16LE(1, 20); hdr.writeUInt16LE(1, 22); hdr.writeUInt32LE(SR, 24); hdr.writeUInt32LE(2 * SR, 28);
  hdr.writeUInt16LE(2, 32); hdr.writeUInt16LE(16, 34); hdr.write("data", 36); hdr.writeUInt32LE(pcm.length, 40);
  fs.mkdirSync(path.dirname(file), { recursive: true });
  fs.writeFileSync(file, Buffer.concat([hdr, pcm]));
}
const wav = path.join(tmp, "groove-drums.wav"), vox = path.join(tmp, "groove-vocals.wav");
wavOf(wav, 12, BPM); wavOf(vox, 12, 0);
// a short song of four stems (a baked speed's step is driven on it in the preview)
const FOUR = ["drums", "bass", "other", "vocals"].map((name) => path.join(tmp, "four", `${name}.wav`));
fs.mkdirSync(path.join(tmp, "four"), { recursive: true });
FOUR.forEach((f, k) => wavOf(f, 12, k ? 0 : BPM));
// a full-length song: 4 stereo 44.1 kHz stems of 4.4 min (drums a click track, the others tones with a slow beat between the channels)
const LONG = ["drums", "bass", "other", "vocals"].map((name, k) => {
  const f = path.join(tmp, "long", `${name}.wav`), secs = 264, n = SR * secs, pcm = Buffer.alloc(4 * n), h = Buffer.alloc(44);
  for (let i = 0; i < n; i++) {
    const t = i / SR, b = t * BPM / 60 % 1, v = k ? 7000 * Math.sin(2 * Math.PI * 110 * (k + 1) * t) : 16000 * Math.exp(-b * 9) * Math.sin(2 * Math.PI * 180 * b);
    pcm.writeInt16LE(Math.round(v), 4 * i); pcm.writeInt16LE(Math.round(v * (0.6 + 0.4 * Math.sin(t * (k + 1)))), 4 * i + 2);
  }
  h.write("RIFF", 0); h.writeUInt32LE(36 + pcm.length, 4); h.write("WAVEfmt ", 8); h.writeUInt32LE(16, 16); h.writeUInt16LE(1, 20); h.writeUInt16LE(2, 22);
  h.writeUInt32LE(SR, 24); h.writeUInt32LE(4 * SR, 28); h.writeUInt16LE(4, 32); h.writeUInt16LE(16, 34); h.write("data", 36); h.writeUInt32LE(pcm.length, 40);
  fs.mkdirSync(path.dirname(f), { recursive: true }); fs.writeFileSync(f, Buffer.concat([h, pcm]));
  return f;
});

// the folder: 4 stem songs (3 subfolders, 1 by name prefix), 5 loose mixes, 1 that won't decode = 10 songs
const FOLDER = path.join(tmp, "drive");
for (const [i, d] of ["01 alpha", "02 beta", "03 gamma"].entries()) { wavOf(path.join(FOLDER, d, "drums.wav"), 3, 100 + 10 * i); wavOf(path.join(FOLDER, d, "bass.wav"), 3, 0); }
wavOf(path.join(FOLDER, "loose", "delta - drums.wav"), 3, 128); wavOf(path.join(FOLDER, "loose", "delta - vocals.wav"), 3, 0);
for (const [i, m] of ["mix one", "mix two", "mix three", "mix four", "mix five"].entries()) wavOf(path.join(FOLDER, `${m}.wav`), 3, 90 + 7 * i);
fs.writeFileSync(path.join(FOLDER, "broken.wav"), Buffer.from("not audio at all ".repeat(400)));
fs.writeFileSync(path.join(FOLDER, "notes.txt"), "not a song");

const profile = path.join(tmp, "profile");
const chrome = spawn(BIN, ["--headless=new", "--remote-debugging-pipe", `--user-data-dir=${profile}`, "--no-first-run",
  "--no-default-browser-check", "--mute-audio", "--autoplay-policy=no-user-gesture-required", "--ignore-gpu-blocklist", "--enable-gpu", "--window-size=1400,1000", ...(process.env.CI ? ["--no-sandbox"] : []), "about:blank"],
{ stdio: ["ignore", "ignore", "ignore", "pipe", "pipe"] });
const [, , , toChrome, fromChrome] = chrome.stdio;
const pending = new Map(), events = [];
let seq = 0, buf = "", session;
fromChrome.setEncoding("utf8");
fromChrome.on("data", (d) => {
  buf += d;
  for (let i; (i = buf.indexOf("\0")) >= 0; buf = buf.slice(i + 1)) {
    const m = JSON.parse(buf.slice(0, i));
    if (m.id) { pending.get(m.id)?.(m); pending.delete(m.id); } else events.push(m);
  }
});
const cdp = (method, params = {}, sessionId = session) => new Promise((res, rej) => {
  pending.set(++seq, (m) => (m.error ? rej(new Error(`${method}: ${m.error.message}`)) : res(m.result)));
  toChrome.write(JSON.stringify({ id: seq, method, params, sessionId }) + "\0");
});
const js = async (expr) => {
  const r = await cdp("Runtime.evaluate", { expression: expr, awaitPromise: true, returnByValue: true });
  if (r.exceptionDetails) throw new Error(r.exceptionDetails.exception?.description || r.exceptionDetails.text);
  return r.result.value;
};
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
/** Wait for expr; a timeout says `what` and, where given, what `seen` (an expression) is on the page then. */
// (what an upload's wait shows when it runs out: the page's own word on it. A fake card whose file can't grow, the
// temp folder at its quota, says "device: emmc i/o error" there, and the wait would only say it timed out)
const UP_STATUS = `document.getElementById("up-status").textContent`;
const until = async (expr, what, ms = 20000, seen = "") => {
  for (const t0 = Date.now(); Date.now() - t0 < ms; await sleep(50)) if (await js(expr)) return;
  throw new Error(`timeout waiting for ${what}${seen ? `: ${JSON.stringify(await js(seen))}` : ""}`);
};
const problems = () => events.flatMap((e) => {
  if (e.method === "Runtime.exceptionThrown") return [e.params.exceptionDetails.exception?.description || e.params.exceptionDetails.text];
  if (e.method === "Runtime.consoleAPICalled" && ["error", "warning", "assert"].includes(e.params.type)) return [e.params.args.map((a) => a.value ?? a.description).join(" ")];
  if (e.method === "Log.entryAdded" && e.params.entry.level === "error" && !/favicon\.ico$/.test(e.params.entry.url || ""))
    return [`${e.params.entry.text} ${e.params.entry.url || ""}`];
  return [];
});

let fail = 0;
// (failed: put back what the check leaves behind when it stops half way, so the checks after it fail only for their own reasons)
const check = async (name, fn, failed = null) => {
  try { await fn(); console.log(`ok   ${name}`); } catch (e) {
    fail++; console.log(`FAIL ${name}\n     ${String(e.message).split("\n").slice(0, 14).join("\n     ")}`);
    if (failed) await failed().catch((x) => console.log(`     (and putting the page back: ${x.message})`));
  }
};
try {
  const { targetId } = await cdp("Target.createTarget", { url: "about:blank" }, undefined);
  session = (await cdp("Target.attachToTarget", { targetId, flatten: true }, undefined)).sessionId;
  for (const d of ["Page", "Runtime", "Log", "DOM"]) await cdp(`${d}.enable`);
  await cdp("Page.addScriptToEvaluateOnNewDocument", { source: `window.__dialogs = [];
    for (const k of ["alert", "confirm", "prompt"]) window[k] = () => { window.__dialogs.push(k); return null; };
    // the packed songs' headers (block 0 of each image the worker returns)
    window.__packed = [];
    const W0 = window.Worker;
    window.Worker = class extends W0 { set onmessage(f) { super.onmessage = (e) => { if (e.data?.image) { window.__packed.push(e.data.image.slice(0, 512)); window.__packedLen = e.data.image.length; } f(e); }; } get onmessage() { return super.onmessage; } };
    // a stand-in Web Serial port: the installer's C core behind /dev/read and /dev/write
    const port = { getInfo: () => ({ usbVendorId: SPRL.USB_VID, usbProductId: SPRL.USB_PID }), open: async () => {}, close: async () => {},
      readable: new ReadableStream({ async pull(c) { for (;;) { const b = new Uint8Array(await (await fetch("/dev/read")).arrayBuffer()); if (b.length) return c.enqueue(b); } } }),
      writable: new WritableStream({ write: (b) => fetch("/dev/write", { method: "POST", body: b }).then(() => {}) }) };
    Object.defineProperty(navigator, "serial", { value: { getPorts: async () => [port], requestPort: async () => port }, configurable: true });` });
  await cdp("Page.navigate", { url: `http://127.0.0.1:${server.address().port}/sp-1ll/` });
  await until(`document.readyState === "complete" && document.getElementById("key").options.length === 25`, "page ready");

  await check("loads: nav link, 24 keys + auto, upload disabled, connect offered", async () => {
    assert.equal(await js(`document.querySelector('nav.tabs [aria-current=page]').textContent`), "[sp-1ll]");
    assert.equal(await js(`document.getElementById("upload").disabled`), true);
    assert.equal(await js(`document.getElementById("connect").disabled`), false);
    // the chord sound: only what the header can carry (no "none"), pad for a new song, its fields and cost shown
    assert.deepEqual(await js(`[...document.getElementById("chord-type").options].map((o) => o.value)`), ["0", "1", "3", "4"]);
    assert.equal(await js(`document.getElementById("chord-type").value`), "0");
    assert.equal(await js(`document.querySelector("#chord-type + .hw-sel [aria-pressed=true]").textContent`), "pad");
    assert.match(await js(`document.getElementById("chord-cost").textContent`), new RegExp(`^${TUNE.defaults()[TUNE.I.cy_pad]} cycles`));
    assert.ok(await js(`document.querySelectorAll("#chord-fields .row").length`) > 0);
  });

  const shown = (sel) => js(`[...document.querySelectorAll(${JSON.stringify(sel)})].filter((e) => e.checkVisibility() && !e.closest("[hidden]")).length`);
  await check("the view: simple by default, the advanced containers not displayed; advanced shows them; the choice survives a reload", async () => {
    const ADV = "#mac-edit, .rack-warn, [aria-label='set settings'], [aria-label='lanes'], [aria-label='scenes'], [aria-label='device tuning'], #cpu-stems, .head .sw";
    const state = () => js(`[document.body.dataset.view, ...[...document.getElementById("view").children].map((b) => b.getAttribute("aria-pressed")), document.getElementById("view-warn").hidden]`);
    await until(`!!document.getElementById("cpu-stems")`, "the rack drawn");
    assert.deepEqual(await state(), ["simple", "true", "false", true]);
    assert.ok(await js(`document.querySelectorAll(".adv").length`) >= 11);
    assert.equal(await shown(".adv, #set-settings, #tune-fields, " + ADV), 0);
    assert.deepEqual(await js(`["connect", "dev", "drop", "bpm", "upload", "play", "item-add"].filter((id) => !document.getElementById(id).checkVisibility())`), [], "simple keeps these");
    assert.ok(await shown(".qk") >= 10, "and the help keys");
    // the switch by keyboard: focus on advanced, enter
    await js(`document.querySelector("#view [data-v=advanced]").focus()`);
    for (const type of ["keyDown", "keyUp"]) await cdp("Input.dispatchKeyEvent", { type, key: "Enter", code: "Enter", windowsVirtualKeyCode: 13, text: type === "keyDown" ? "\r" : undefined });
    assert.deepEqual(await state(), ["advanced", "false", "true", true]);
    // (each counted on its own, and waited for: one of them is drawn after the page's first async step)
    const six = () => js(`["#set-settings", "#tune-fields", "#mac-edit", "#cpu-stems", "[aria-label='lanes']", "[aria-label='scenes']"].map((s) => [...document.querySelectorAll(s)].filter((e) => e.checkVisibility() && !e.closest("[hidden]")).length)`);
    for (const t0 = Date.now(); (await six()).reduce((a, b) => a + b) < 6 && Date.now() - t0 < 20000;) await sleep(50);
    assert.deepEqual(await six(), [1, 1, 0, 1, 2, 1], "set settings, tuning, macro editor (empty with no stem: not displayed), cpu per stem, lanes (2), scenes");
    await cdp("Page.reload");
    await until(`document.readyState === "complete" && document.getElementById("key").options.length === 25 && !!document.getElementById("cpu-stems")`, "page ready again");
    assert.deepEqual(await state(), ["advanced", "false", "true", true]); // and the checks below run in advanced
  });

  await check("the wash: a knob turned 0 ms and 100 ms before a reload is there after it (both ways to reload), and in the store; the amounts are kept; a second page's change and this one's are both kept", async () => {
    const ready = `document.readyState === "complete" && document.getElementById("key").options.length === 25 && !!document.getElementById("cpu-stems")`;
    // the knob: the cut curve's second point, v dB down (its place to hold says where it is; the arrows move it a dB a step)
    const DB = `(() => { const t = document.querySelectorAll("#wash-cut-box .cp")[1]?.getAttribute("aria-valuetext") || ""; return /the floor/.test(t) ? 48 : -parseFloat(t.split("· ")[1]); })()`;
    const lowcut = () => js(DB);
    const turn = (v) => `for (let k = 0; k < 60 && ${DB} !== ${v}; k++) document.querySelectorAll("#wash-cut-box .cp")[1].dispatchEvent(new KeyboardEvent("keydown", { key: ${DB} < ${v} ? "ArrowDown" : "ArrowUp" }));`;
    const stored = () => js(`new Promise((res) => { const r = indexedDB.open("sp-1ll", 2); r.onsuccess = () => { const q = r.result.transaction("settings").objectStore("settings").get("wash"); q.onsuccess = () => res(q.result?.cut ? -q.result.cut.pts[1].db : null); }; })`);
    let v = (await lowcut()) === 9.5 ? 5.5 : 9.5; // (half dBs: the arrows keep to them from where a fresh wash's point is; the four turns and the other page's stay within the neighbors' reach)
    for (const wait of [0, 100]) {
      for (const how of ["page", "script"]) {
        v += 3;
        // (the turn and the reload in one script: nothing of the test's own time between them but the wait)
        if (how === "script") await js(`${turn(v)} setTimeout(() => location.reload(), ${wait}); 0`);
        else { await js(`${turn(v)} 0`); if (wait) await sleep(wait); await cdp("Page.reload"); }
        await sleep(300);
        await until(ready, "page ready again");
        await until(`${DB} === ${v}`, `the cut point ${v} dB down after a reload ${wait} ms after the turn (${how})`);
      }
    }
    for (const t0 = Date.now(); (await stored()) !== v && Date.now() - t0 < 5000;) await sleep(50);
    assert.equal(await stored(), v, "and the store has it");
    assert.equal(await js(`localStorage.getItem("sp-1ll.wash.pending")`), null, "nothing left pending");
    // the stems' amounts are kept with the wash: a page that starts with no stems has them still (they went back to the default)
    const amounts = () => js(`import("/sp-1ll/washpanel.mjs").then((m) => m.wash().amt)`);
    const setAmounts = async (amt, low) => {
      await js(`import("/sp-1ll/washpanel.mjs").then((m) => { const w = m.wash(); w.amt = ${JSON.stringify(amt)}; w.group = ${amt ? 15 : 0}; ${turn(low)} })`);
      for (const t0 = Date.now(); (await stored()) !== low && Date.now() - t0 < 5000;) await sleep(50);
    };
    await setAmounts([10, 20, 30, 40], v + 1);
    await cdp("Page.reload"); await sleep(300); await until(ready, "page ready again");
    await until(`${DB} === ${v + 1}`, "the wash back");
    assert.deepEqual(await amounts(), [10, 20, 30, 40], "the amounts after a reload");
    await setAmounts(null, v);
    // lo-fi and bits, and a tempo typed (the set tempo plate's field, the project's), are there after a reload in the
    // same task as the change: they are put down at once, not only into the store
    { const put = (id, val) => `(() => { const e = document.getElementById("${id}"); e.value = "${val}"; e.dispatchEvent(new Event("input", { bubbles: true })); e.dispatchEvent(new Event("change", { bubbles: true })); })();`;
      const reloaded = async (script) => { await js(`${script} location.reload(); 0`).catch(() => {}); await sleep(300); await until(ready, "page ready again"); };
      const lit = (id) => js(`document.querySelector("#${id} + .hw-sel [aria-pressed=true]").textContent`);
      for (const [lofi, bits, name] of [["0", "16", "off"], ["1", "8", "24k"], ["0", "12", "off"], ["1", "12", "24k"]]) { // (the last: the default again)
        await reloaded(put("lofi", lofi) + put("bits", bits));
        await until(`document.getElementById("lofi").value === "${lofi}" && document.getElementById("bits").value === "${bits}"`, `lo-fi ${name}, ${bits} bits after a reload`, 5000);
        assert.deepEqual([await lit("lofi"), await lit("bits")], [name, bits], "and the lit choices");
      }
      for (const id of ["st-bpm", "project"]) for (let i = 0; i < 10; i++) {
        const bpm = 91 + i + (id === "project" ? 20 : 0);
        await reloaded(put(id, bpm));
        await until(`+document.getElementById("${id}").value === ${bpm}`, `${id} ${bpm} after a reload in the task it was typed in (try ${i + 1})`, 5000);
      }
      await reloaded(put("project", ""));
      assert.equal(await js(`+document.getElementById("project").value || 0`), 0, "no project tempo again"); }
    // two pages: a change in one is in the other before the other's next change, so the store's last write has both
    { const { targetId } = await cdp("Target.createTarget", { url: await js(`location.href`) }, undefined);
      const other = (await cdp("Target.attachToTarget", { targetId, flatten: true }, undefined)).sessionId;
      const js2 = async (expr) => (await cdp("Runtime.evaluate", { expression: expr, awaitPromise: true, returnByValue: true }, other)).result.value;
      for (const t0 = Date.now(); !(await js2(ready + ` && document.querySelectorAll("#wash-cut-box .cp").length > 1`)) && Date.now() - t0 < 20000;) await sleep(100);
      const levels0 = await js(`document.getElementById("wash-levels").value`), theirs = levels0 === "3" ? "4" : "3";
      await js(`${turn(v + 2)} 0`); // here: the cut curve
      for (const t0 = Date.now(); (await js2(DB)) !== v + 2 && Date.now() - t0 < 5000;) await sleep(50);
      assert.equal(await js2(DB), v + 2, "the other page has this page's cut curve");
      await js2(`(() => { const e = document.getElementById("wash-levels"); e.value = "${theirs}"; e.dispatchEvent(new Event("change")); })()`); // there: the levels
      await sleep(1000);
      await cdp("Target.closeTarget", { targetId }, undefined);
      await cdp("Page.reload"); await sleep(300); await until(ready, "page ready again");
      await until(`document.getElementById("wash-levels").value === "${theirs}"`, "the other page's levels here after a reload");
      assert.equal(await lowcut(), v + 2, "and this page's cut curve: neither change lost");
      await js(`(() => { const e = document.getElementById("wash-levels"); e.value = "${levels0}"; e.dispatchEvent(new Event("change")); })(); ${turn(0)} 0`); // (the curve as a fresh wash has it)
      for (const t0 = Date.now(); (await stored()) !== 0 && Date.now() - t0 < 5000;) await sleep(50); }
  });

  const drag = async (i, from, to) => { // fader i from / to a fraction of its slot (0 bottom, 1 top), the readout while held
    const r = await js(`(() => { const h = document.querySelectorAll("#dev .fhit")[${i}]; h.scrollIntoView({ block: "center" }); const b = h.getBoundingClientRect(); return [b.x + b.width / 2, b.top, b.height]; })()`);
    const y = (f) => r[1] + 18 + (1 - f) * (r[2] - 36);
    await cdp("Input.dispatchMouseEvent", { type: "mousePressed", x: r[0], y: y(from), button: "left", buttons: 1, clickCount: 1 });
    for (let k = 1; k <= 6; k++) await cdp("Input.dispatchMouseEvent", { type: "mouseMoved", x: r[0], y: y(from + (to - from) * k / 6), button: "left", buttons: 1 });
    const ro = await js(`document.getElementById("readout").textContent`);
    await cdp("Input.dispatchMouseEvent", { type: "mouseReleased", x: r[0], y: y(to), button: "left", buttons: 0, clickCount: 1 });
    return ro;
  };
  const capV = (i) => js(`+document.querySelectorAll("#dev .cap")[${i}].dataset.v`);

  await check("a fader with no stem moves under the pointer and writes nothing", async () => {
    assert.equal(await capV(1), 0);
    assert.equal(await drag(1, 0.1, 0.8), "fader 2 · drop a stem here");
    assert.ok(Math.abs(await capV(1) - 0.8) < 0.1, `cap at ${await capV(1)}`);
    assert.equal(await js(`document.querySelectorAll("#stems li").length`), 0);
    assert.equal(await js(`document.getElementById("fader-legend").textContent`), "level · stem trim");
  });

  await check("a 44.1 kHz wav: decoded at 48 kHz, role from the name, detection in the worker within 1 %", async () => {
    const { root } = await cdp("DOM.getDocument");
    const { nodeId } = await cdp("DOM.querySelector", { nodeId: root.nodeId, selector: "#files" });
    await cdp("DOM.setFileInputFiles", { nodeId, files: [wav] });
    await until(`/^detected/.test(document.getElementById("detect-status").textContent)`, "detection");
    const bpm = +(await js(`document.getElementById("bpm").value`));
    assert.ok(Math.abs(bpm / BPM - 1) < 0.01, `bpm ${bpm}`);
    assert.match(await js(`document.getElementById("stem-status").textContent`), /1 stem, 0:12 at 48 khz/);
    assert.equal(await js(`document.querySelector("#stems select").value`), "0"); // "drums" in the name
    assert.equal(await js(`document.getElementById("title").value`), "groove");
  });

  await check("overrides: x2, /2, nudge, key by hand, tempo match off disables the grid controls", async () => {
    const v = async () => +(await js(`document.getElementById("bpm").value`));
    const b0 = await v();
    await js(`document.getElementById("x2").click()`);
    assert.equal(await v(), Math.round(b0 * 200) / 100);
    await js(`document.getElementById("half").click()`);
    assert.equal(await v(), b0);
    assert.equal(await js(`document.getElementById("bpm-src").textContent`), "by hand");
    const d0 = await js(`parseFloat(document.getElementById("downbeat").textContent)`);
    await js(`document.getElementById("db-ms+").click()`);
    assert.ok(Math.abs(await js(`parseFloat(document.getElementById("downbeat").textContent)`) - d0 - 0.01) < 0.0015);
    // a tempo out of range is not taken, and the field says the one in use; "+1 beat" stays inside the song (12 s)
    await js(`(() => { const x = document.getElementById("bpm"); x.value = "1000"; x.dispatchEvent(new Event("change")); })()`);
    assert.equal(await v(), b0, "bpm 1000: the field back at the tempo in use");
    for (let k = 0; k < 40; k++) await js(`document.getElementById("db-beat+").click()`);
    { const d = await js(`parseFloat(document.getElementById("downbeat").textContent)`); assert.ok(d >= 0 && d < 12, `the downbeat after 40 beats on: ${d} s`); }
    await js(`(() => { const s = document.getElementById("key"); s.value = String(9 | 0x80); s.dispatchEvent(new Event("change")); })()`);
    assert.equal(await js(`document.getElementById("key").selectedOptions[0].textContent`), "a minor");
    assert.equal(await js(`document.querySelector("#key + .hw-sel .ro").textContent`), "a minor"); // the readout shows it
    // its lit menu: auto, then 12 majors and 12 minors; the keyboard moves and picks, the focus comes back
    await js(`document.querySelector("#key + .hw-sel button.pick").click()`);
    assert.equal(await js(`document.querySelectorAll("#key + .hw-sel .menu .entry").length`), 25);
    assert.equal(await js(`document.activeElement.querySelector("b").textContent`), "am");
    const keyDown = (k) => js(`document.activeElement.dispatchEvent(new KeyboardEvent("keydown", { key: "${k}", bubbles: true }))`);
    await keyDown("ArrowUp"); await keyDown("ArrowUp"); await keyDown("ArrowRight");
    assert.equal(await js(`document.activeElement.querySelector("b").textContent`), "a#");
    await js(`document.activeElement.click()`);
    assert.equal(await js(`document.getElementById("key").value`), String(10)); // a# major
    assert.equal(await js(`document.querySelector("#key + .hw-sel .ro").textContent`), "a# major");
    assert.equal(await js(`document.activeElement.ariaLabel`), "key");
    assert.equal(await js(`document.querySelector(".menu")`), null);
    await js(`document.activeElement.click()`); await keyDown("Escape");
    assert.equal(await js(`document.querySelector(".menu") === null && document.activeElement.ariaLabel`), "key");
    await js(`document.getElementById("match").click()`);
    assert.equal(await js(`document.getElementById("db-beat+").disabled`), true);
    assert.match(await js(`document.getElementById("up-status").textContent`), /connect the installer first/);
  });

  await check("device tuning: every field in every group set by its control, keys keep focus, an insane edit says why, device buttons need a link", async () => {
    // counts from tune.mjs (sp-1ll.mjs pins them against sprl_tune.py): a hidden input per field, and a control for each
    assert.equal(await js(`document.querySelectorAll("#tune-fields input[type=number]").length`), TUNE.N);
    assert.equal(await js(`new Set([...document.querySelectorAll("#tune-fields [data-i]")].map((e) => e.dataset.i)).size`), TUNE.N);
    assert.equal(await js(`document.getElementById("tune-led_1").value`), "0");
    for (const id of ["tune-read", "tune-write", "tune-reset"]) assert.equal(await js(`document.getElementById("${id}").disabled`), true);
    // each field through its own control (a cost lit into the load first, so its block shows), then back to its default
    const unset = await js(`(() => {
      const bad = [], key = (e, k) => e.dispatchEvent(new KeyboardEvent("keydown", { key: k, bubbles: true }));
      for (const [i, [name, def, , hi]] of ${JSON.stringify(TUNE.FIELDS)}.entries()) {
        const input = document.getElementById("tune-" + name), els = [...document.querySelectorAll('#tune-fields [data-i="' + i + '"]')];
        const load = els.find((e) => e.matches("[data-load]")), lit = load?.getAttribute("aria-pressed") === "true";
        if (load && !lit) load.click();
        const c = els.find((e) => e.getAttribute("role") === "slider" && e.checkVisibility());
        if (c) { c.focus(); key(c, def < hi ? "ArrowUp" : "ArrowDown"); }
        else els.find((e) => e.matches("button.k") || (e.matches("button:not([data-load])") && e.getAttribute("aria-pressed") !== "true"))?.click(); // a key toggles
        if (+input.value === def) bad.push(name);
        input.value = def; input.dispatchEvent(new Event("input"));
        if (load && !lit) load.click();
      }
      return bad;
    })()`);
    assert.deepEqual(unset, []);
    // real arrow keys step the same control twice: the drawer redraws without taking focus away
    const t4 = TUNE.I.track_mv_4, def4 = TUNE.FIELDS[t4][1];
    await js(`document.querySelector('#tune-fields .h[data-i="${t4}"]').focus()`);
    for (let k = 0; k < 2; k++) await cdp("Input.dispatchKeyEvent", { type: "keyDown", key: "ArrowRight", code: "ArrowRight", windowsVirtualKeyCode: 39 });
    assert.equal(await js(`document.activeElement.dataset.i`), String(t4));
    assert.equal(await js(`document.getElementById("tune-track_mv_4").value`), String(def4 + 2));
    assert.equal(await js(`document.querySelector("#tune-hint b").textContent`), "track_mv_4");
    assert.equal(await js(`document.querySelector("#tune-ro s").textContent.trim()`), String(def4 + 2));
    await js(`(() => { const i = document.getElementById("tune-track_mv_4"); i.value = "${def4}"; i.dispatchEvent(new Event("input")); })()`);
    // led_2 stepped down onto led_1's output: the status says why it can't be written
    const led2 = `document.querySelector('#tune-fields [data-i="${TUNE.I.led_2}"]')`;
    await js(`${led2}.dispatchEvent(new KeyboardEvent("keydown", { key: "ArrowDown", bubbles: true }))`);
    assert.match(await js(`document.getElementById("tune-status").textContent`), /^can't write: led_1\.\.led_8/);
    assert.equal(await js(`document.getElementById("tune-status").classList.contains("error")`), true);
    await js(`${led2}.dispatchEvent(new KeyboardEvent("keydown", { key: "ArrowUp", bubbles: true }))`);
    assert.equal(await js(`document.getElementById("tune-led_2").value`), "1");
    assert.equal(await js(`document.getElementById("tune-status").classList.contains("error")`), false);
  });

  await check("chords, note track, chains, presets, project tempo", async () => {
    await js(`(() => { const s = document.getElementById("chord-type"); s.value = "3"; s.dispatchEvent(new Event("change")); })()`);
    assert.match(await js(`document.getElementById("chord-cost").textContent`), /^300 cycles/);
    assert.ok(await js(`[...document.querySelectorAll("#chord-fields label")].some((l) => l.textContent === "source")`));
    await until(`/nothing to analyze/.test(document.getElementById("nt-status").textContent)`, "note track status"); // a drums stem only
    // the rack: a column per fader, the loaded stem's chain as modules, the rest of the chain on its sheet
    assert.equal(await js(`document.querySelectorAll("#rack .col4").length`), 4);
    assert.equal(await js(`document.querySelector("#rack .col4 h2").textContent`), "drums");
    const sum = `document.querySelector('#rack .col4[data-i="0"] summary').textContent`;
    assert.equal(await js(sum), "chain · default");
    assert.equal(await js(`document.querySelectorAll("#rack button.pick[aria-label^='drums node'][aria-label$=type]").length`), 4);
    await js(`document.querySelector("[aria-label='drums filter on at start']").click()`);
    assert.equal(await js(sum), "chain · filter > color > space");
    assert.equal(await js(`document.querySelector("[aria-label='drums filter on at start']").getAttribute("aria-pressed")`), "true");
    // the type menu: every effect with its cost as admit() has it, take out, the position row
    await js(`document.querySelector("[aria-label='drums node 2 type']").click()`);
    const entries = `[...document.querySelectorAll(".mod .menu .entry")].map((e) => [e.querySelector("b").textContent, e.querySelector(".mono").textContent, e.querySelector(".led").className])`;
    const ty = await js(entries);
    assert.deepEqual(ty.map((e) => e[0]), ["filter", "tape color", "echo-verb", "auto-wah", "whammy", "take out"]);
    // no name breaks inside a word ("whamm y"): each title takes at most a line per word
    assert.deepEqual(await js(`[...document.querySelectorAll(".mod .menu .entry b")].filter((b) => { const r = document.createRange(); r.selectNodeContents(b);
      return new Set([...r.getClientRects()].map((x) => Math.round(x.top))).size > b.textContent.split(/[ -]/).length; }).map((b) => b.textContent)`), []);
    assert.deepEqual(ty[1], ["tape color", `${C.admit([G.chainRecord({ ...(() => { const c = C.fromRecord(new Uint8Array(48)); c.nodes[0].on = c.nodes[1].on = true; return c; })(), tag: 0 })],
      TUNE.defaults(), { lofi: 1, mono: 1 }).nodes[0][1].cost} cy`, "led on"]); // a new upload is lo-fi, 24 kHz: the default
    await js(`[...document.querySelectorAll(".mod .menu .entry")].find((e) => e.textContent.startsWith("whammy")).click()`);
    assert.equal(await js(sum), "chain · filter > whammy > space");
    assert.equal(await js(`document.activeElement.ariaLabel`), "drums node 2 type"); // the focus back on the readout
    await js(`document.activeElement.click()`);
    await js(`[...document.querySelectorAll(".mod .menu [aria-label='drums node 2 position'] button")][3].click()`); // to slot 4: the menu follows
    assert.equal(await js(sum), "chain · filter > space > whammy");
    assert.equal(await js(`document.querySelector(".menu").ariaLabel`), "drums node 4 type");
    await js(`[...document.querySelectorAll(".mod .menu .entry")].find((e) => e.textContent.startsWith("take out")).click()`);
    assert.equal(await js(sum), "chain · filter > space");
    assert.equal(await js(`document.querySelector("[aria-label='drums node 4 type'] .ro").textContent`), "add an effect");
    await js(`document.querySelector("[aria-label='drums node 4 type']").click()`);
    await js(`[...document.querySelectorAll(".vacant .menu .entry")].find((e) => e.textContent.startsWith("echo-verb")).click()`);
    assert.equal(await js(sum), "chain · filter > space > space");
    // the split: a notch on the groove
    await js(`document.querySelector("[aria-label='drums split before slot 3']").click()`);
    assert.equal(await js(sum), "chain · filter | space > space");
    await js(`document.querySelector("[aria-label='drums split before slot 3']").click()`);
    assert.equal(await js(sum), "chain · filter > space > space");
    // the preset menu: save the chain as one
    await js(`document.querySelector("[aria-label='drums preset']").click()`);
    await js(`(() => { document.querySelector("[aria-label='drums preset name']").value = "dark"; document.querySelector("[aria-label='drums save as preset']").click(); })()`);
    await until(`/saved "dark"/.test(document.getElementById("preset-status").textContent)`, "preset saved");
    await until(`document.querySelector("#presets li span")?.textContent === "dark"`, "the preset listed"); // listed after the status
    await until(`/\\(dark\\)$/.test(${sum})`, "tagged: it is the preset's record");
    // a built-in preset
    await js(`document.querySelector("[aria-label='drums preset']").click()`);
    assert.ok(await js(`[...document.querySelectorAll(".presetbar .menu .entry")].every((e) => / cy$/.test(e.querySelector(".mono").textContent))`), "each preset's cost");
    await js(`[...document.querySelectorAll(".presetbar .menu .entry")].find((e) => e.querySelector("b").textContent === "echo wash").click()`);
    assert.equal(await js(sum), "chain · space (echo wash)");
    assert.equal(await js(`document.querySelector("[aria-label='drums preset'] .ro").textContent`), "echo wash");
    // the stem's switches: mono lit and held (a mono wav: its channels are equal), 24 khz is the song's lo-fi row, a moving node can't bake
    assert.equal(await js(`document.querySelector("[aria-label='drums mono: its channels are equal']").getAttribute("aria-pressed")`), "true");
    assert.equal(await js(`document.querySelector("[aria-label='drums mono: its channels are equal']").getAttribute("aria-disabled")`), "true");
    // the stem's lo-fi selector; one stem: the upload's lo-fi row follows it, and the row sets the stem
    const lofiSel = (t) => `[...document.querySelectorAll("[aria-label='drums lo-fi'] button")].find((b) => b.textContent === "${t}")`;
    const m0 = +(await js(`document.getElementById("cpu-num").dataset.model`));
    // a new upload is lo-fi: 24 kHz at 12 bits, the stem with it
    assert.deepEqual(await js(`[document.getElementById("lofi").value, document.getElementById("bits").value]`), ["1", "12"]);
    assert.equal(await js(`${lofiSel("24k")}.getAttribute("aria-pressed")`), "true");
    await js(`${lofiSel("off")}.click()`);
    assert.equal(await js(`document.getElementById("lofi").value`), "0");
    assert.equal(await js(`${lofiSel("off")}.getAttribute("aria-pressed")`), "true");
    assert.notEqual(+(await js(`document.getElementById("cpu-num").dataset.model`)), m0, "lo-fi moves the meter");
    await js(`[...document.querySelectorAll("#lofi + .hw-sel button")].find((b) => b.textContent === "24k").click()`);
    assert.equal(await js(`${lofiSel("24k")}.getAttribute("aria-pressed")`), "true");
    assert.equal(+(await js(`document.getElementById("cpu-num").dataset.model`)), m0);
    assert.equal(await js(`document.querySelector(".sw .soon")`), null);
    assert.equal(await js(`[...document.querySelectorAll("#brake button")].every((b) => b.disabled)`), true);
    await js(`document.getElementById("match").click()`); // tempo match back on
    await js(`(() => { const i = document.getElementById("project"); i.value = "126"; i.dispatchEvent(new Event("change")); })()`);
    assert.equal(await js(`document.getElementById("stretch-row").hidden`), false);
    assert.equal(await js(`document.getElementById("stretch").value`), "stretched");
    assert.match(await js(`document.getElementById("stretch-note").textContent`), /-> 126 bpm/);
  });

  await check("performance: settings, 4 lanes, 8 shapes, scenes up to 16, set list; upload needs a link", async () => {
    assert.equal(await js(`document.querySelectorAll("#set-lanes > li").length`), 4);
    assert.equal(await js(`document.querySelectorAll("#set-shapes > li").length`), 8);
    assert.ok(await js(`[...document.querySelectorAll("#set-settings label")].some((l) => l.textContent === "master record")`), "the master record setting");
    assert.equal(await js(`document.getElementById("set-upload").disabled`), true);
    for (let k = 0; k < 16; k++) await js(`document.getElementById("scene-add").click()`);
    assert.equal(await js(`document.querySelectorAll("#set-scenes > li").length`), 16);
    assert.equal(await js(`document.getElementById("scene-add").disabled`), true);
    await js(`[...document.querySelectorAll("#set-scenes > li")][2].querySelector("button").click()`); // scene 3 to the set list
    await js(`document.getElementById("sep-add").click()`);
    assert.deepEqual(await js(`[...document.querySelectorAll("#set-items > li > span")].map((s) => s.textContent)`), ["1.1 · scene 3", "1.2 · separator"]);
    await js(`(() => { const s = document.querySelector("#set-lanes > li select"); s.value = "shape"; s.dispatchEvent(new Event("change")); })()`);
    await js(`(() => { const l = [...document.querySelectorAll("#set-lanes > li:first-child label")].find((x) => x.textContent === "binding");
      const s = document.getElementById(l.htmlFor); s.value = "chord"; s.dispatchEvent(new Event("change")); })()`);
    assert.ok(await js(`[...document.querySelectorAll("#set-lanes > li")][0].textContent.includes("level")`), "chord binding: level / tone");
    await js(`[...document.querySelectorAll("#set-items button")].find((b) => b.textContent === "remove").click()`);
    assert.equal(await js(`document.querySelectorAll("#set-items > li").length`), 1);
  });

  await check("rocker hold menus: the set's ratchet packs set byte 167 = 2 (77 left 0), arpeggiator 77 = 2 (167 back to 0); a song's ratchet is chord param 12 = 3", async () => {
    const pickIn = (box, v) => js(`(() => { const l = [...document.querySelectorAll("${box} label")].find((x) => x.textContent === "rocker hold");
      const s = document.getElementById(l.htmlFor); s.value = ${JSON.stringify(v)}; s.dispatchEvent(new Event("change")); })()`);
    // what the upload would pack from the set as the page saved it (IndexedDB "settings" / "set")
    const packed = `(async () => { const d = await new Promise((res, rej) => { const r = indexedDB.open("sp-1ll"); r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error); });
      const set = await new Promise((res, rej) => { const r = d.transaction("settings").objectStore("settings").get("set"); r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error); });
      d.close();
      const rec = (await import(new URL("set.mjs", location.href).href)).setRecord({ settings: set.settings });
      return rec[77] + "," + rec[167]; })()`;
    for (const [v, want] of [["ratchet", "0,2"], ["arpeggiator", "2,0"], ["chords", "1,0"], ["ratchet", "0,2"], ["", "0,0"]]) {
      await pickIn("#set-settings", v);
      await until(`${packed}.then((x) => x === "${want}")`, `rocker hold "${v}" packed as ${want}`, 5000);
    }
    await pickIn("#chord-fields", "3");
    await js(`document.getElementById("chord-type").dispatchEvent(new Event("change"))`); // drawn again from the params
    assert.equal(await js(`(() => { const l = [...document.querySelectorAll("#chord-fields label")].find((x) => x.textContent === "rocker hold");
      const s = document.getElementById(l.htmlFor); return s.value + " " + s.selectedOptions[0].textContent; })()`), "3 ratchet");
    await pickIn("#chord-fields", "0");
  });

  await check("chord settings: chord layout packs set byte 169 (wide = 2 by default, steps = 1), chord replaces byte 170 (other = 2, off = 1), chord fader 3 byte 171 (filter = 2, bend = 1); function + rwd held byte 172 (off by default, brake = 2)", async () => {
    const pickIn = (label, v) => js(`(() => { const l = [...document.querySelectorAll("#set-settings label")].find((x) => x.textContent === ${JSON.stringify(label)});
      const s = document.getElementById(l.htmlFor); s.value = ${JSON.stringify(v)}; s.dispatchEvent(new Event("change")); })()`);
    const packed = `(async () => { const d = await new Promise((res, rej) => { const r = indexedDB.open("sp-1ll"); r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error); });
      const set = await new Promise((res, rej) => { const r = d.transaction("settings").objectStore("settings").get("set"); r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error); });
      d.close();
      const rec = (await import(new URL("set.mjs", location.href).href)).setRecord({ settings: set.settings });
      return [...rec.subarray(169, 173)].join(","); })()`;
    await until(`${packed}.then((x) => x === "2,2,2,0")`, "the defaults packed as 2,2,2,0", 5000);
    for (const [label, v, want] of [["chord layout", "steps", "1,2,2,0"], ["chord replaces", "off", "1,1,2,0"], ["chord fader 3", "bend", "1,1,1,0"], ["chord replaces", "other", "1,2,1,0"], ["chord layout", "wide", "2,2,1,0"], ["chord fader 3", "filter", "2,2,2,0"], ["function + rwd held", "brake", "2,2,2,2"], ["function + rwd held", "off", "2,2,2,1"], ["function + rwd held", "", "2,2,2,0"]]) {
      await pickIn(label, v);
      await until(`${packed}.then((x) => x === "${want}")`, `${label} "${v}" packed as ${want}`, 5000);
    }
  });

  await check("the granular map: a control set here shows its default targets to edit, and packs into set bytes 192-478", async () => {
    const lab = (t) => `[...document.querySelectorAll("#set-settings label")].find((x) => x.textContent === ${JSON.stringify(t)})`;
    const put = (t, v) => js(`(() => { const s = document.getElementById(${lab(t)}.htmlFor); s.value = ${JSON.stringify(v)}; s.dispatchEvent(new Event("change")); })()`);
    const packed = `(async () => { const d = await new Promise((res, rej) => { const r = indexedDB.open("sp-1ll"); r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error); });
      const set = await new Promise((res, rej) => { const r = d.transaction("settings").objectStore("settings").get("set"); r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error); });
      d.close();
      const rec = (await import(new URL("set.mjs", location.href).href)).setRecord({ settings: set.settings });
      return [...rec.subarray(192 + 123, 192 + 132)].join(","); })()`;
    assert.equal(await js(`document.getElementById(${lab("granular fader 4")}.htmlFor).selectedOptions[0].textContent`), "default: ring");
    assert.equal(await js(`${lab("fader 4 target 1")} === undefined`), true);
    await put("granular fader 4", "own");
    assert.equal(await js(`document.getElementById(${lab("fader 4 target 1")}.htmlFor).value`), "bank wet");
    await until(`${packed}.then((x) => x === "1,10,16,0,230,8,0,77,242")`, "the default targets, now the set's", 5000);
    await put("fader 4 target 1", "pitch");
    await put("fader 4 target 1 to", "200");
    await js(`document.getElementById(${lab("fader 4 bipolar")}.htmlFor).click()`);
    await until(`${packed}.then((x) => x === "3,3,16,0,200,8,0,77,242")`, "pitch, bipolar, to 200", 5000);
    assert.equal(await js(`${lab("track 1 target 1")} === undefined`), true);
    await put("granular fader 4", "");
    await until(`${packed}.then((x) => x === "0,0,0,0,0,0,0,0,0")`, "back to the default", 5000);
    assert.equal(await js(`${lab("fader 4 target 1")} === undefined`), true);
    // a menu with an empty default: back on it, it is the default again when the settings are drawn anew (not its first numbered choice)
    await put("wash entry", "2");
    await put("wash entry", "");
    await put("wash ramp", "8");
    await put("wash ramp", "");
    await put("granular fader 4", "own");
    await put("granular fader 4", "");
    for (const t of ["wash entry", "wash ramp"]) assert.equal(await js(`document.getElementById(${lab(t)}.htmlFor).selectedOptions[0].textContent`), "device default", t);
  });

  await check("jams: the panel; making the pool and adding a jam need a link and a pool", async () => {
    assert.equal(await js(`document.getElementById("pool-create").disabled`), true);
    assert.equal(await js(`document.getElementById("jam-add").disabled`), true);
    assert.equal(await js(`document.querySelectorAll("#jams > li").length`), 0);
    assert.match(await js(`document.getElementById("jam-status").textContent`), /connect the installer/);
    // the jam editor opens from a jam's edit button only (tools/web/test/jam-edit.mjs drives its session)
    assert.equal(await js(`document.getElementById("jam-edit").hidden`), true);
    assert.equal(await js(`document.getElementById("je-grid").options.length`), 6);
  });

  await check("a folder of 10 songs: grouped, uploaded unattended, the one that won't decode says why; picked again: skipped", async () => {
    assert.equal(await js(`document.getElementById("batch-split-row").hidden`), true); // split is the desktop studio's
    assert.equal(await js(`document.getElementById("set-status").textContent`), "connect the installer to upload the set.");
    await js(`document.getElementById("connect").click()`);
    await until(`/no song catalog/.test(document.getElementById("lib-status").textContent)`, "connected, empty card");
    assert.equal(await js(`document.getElementById("set-status").textContent`), "ready to upload the set."); // (connected: no more "connect")
    await js(`document.getElementById("first-ok").click()`);
    const pick = async () => {
      const { root } = await cdp("DOM.getDocument");
      const { nodeId } = await cdp("DOM.querySelector", { nodeId: root.nodeId, selector: "#folder" });
      await cdp("DOM.setFileInputFiles", { nodeId, files: [FOLDER] });
      await until(`document.querySelectorAll("#batch > li").length === 10`, "10 songs in the queue");
    };
    await pick();
    assert.deepEqual(await js(`[...document.querySelectorAll("#batch > li > span:first-child")].map((s) => s.textContent)`),
      ["01 alpha · drums, bass", "02 beta · drums, bass", "03 gamma · drums, bass", "broken · mix", "delta · drums, vocals",
        "mix five · mix", "mix four · mix", "mix one · mix", "mix three · mix", "mix two · mix"]);
    await until(`!document.getElementById("batch-run").disabled`, "the connect reads to end");
    await js(`document.getElementById("batch-run").click()`);
    await until(`/failed\.$/.test(document.getElementById("batch-status").textContent)`, "the queue to finish", 240000);
    assert.equal(await js(`document.getElementById("batch-status").textContent`), "9 uploaded, 0 already on the card, 1 failed.");
    const rows = await js(`[...document.querySelectorAll("#batch > li > span:last-child")].map((s) => s.textContent)`);
    assert.match(rows[3], /^failed: can't decode broken\.wav/);
    assert.deepEqual(rows.filter((r) => r === "done").length, 9);
    await until(`document.querySelectorAll("#songs > li").length === 9`, "9 songs listed");
    assert.match(await js(`document.getElementById("lib-status").textContent`), /^9 songs on the card\.$/);
    assert.equal(await js(`document.getElementById("batch-run").textContent`), "retry failed");
    await pick(); // the same folder again: nothing new to write
    await until(`!document.getElementById("batch-run").disabled`, "the library read to end");
    await js(`document.getElementById("batch-run").click()`);
    await until(`/failed\.$/.test(document.getElementById("batch-status").textContent)`, "the second run", 240000);
    assert.equal(await js(`document.getElementById("batch-status").textContent`), "0 uploaded, 9 already on the card, 1 failed.");
    assert.equal(await js(`document.querySelectorAll("#songs > li").length`), 9);
  });
  await check("the rack: the meter is the cost model, a module toggle is in the uploaded header, a refusal shows", async () => {
    // a fresh song: drums + vocals
    while (await js(`!!document.querySelector("#stems button.rm")`)) await js(`document.querySelector("#stems button.rm").click()`);
    const { root } = await cdp("DOM.getDocument");
    const { nodeId } = await cdp("DOM.querySelector", { nodeId: root.nodeId, selector: "#files" });
    await cdp("DOM.setFileInputFiles", { nodeId, files: [wav, vox] });
    await until(`/^2 stems/.test(document.getElementById("stem-status").textContent) && document.querySelectorAll("[aria-label='vocals filter on at start']").length`, "2 stems in the rack");
    const model = async () => +(await js(`document.getElementById("cpu-num").dataset.model`));
    // a new upload is lo-fi (24 kHz); this check costs the song at 48 kHz: the lo-fi row off, both stems with it
    assert.equal(await js(`document.getElementById("lofi").value`), "1");
    await js(`[...document.querySelectorAll("#lofi + .hw-sel button")].find((b) => b.textContent === "off").click()`);
    const want = (recs) => C.admit(recs, TUNE.defaults(), { lofi: 0, resample: false, mono: 3 }); // both wavs mono: mono on
    const zero = new Uint8Array(48);
    assert.equal(await model(), want([zero, zero]).model);
    await js(`document.querySelector("[aria-label='drums filter on at start']").click()`);
    const c = C.fromRecord(zero); c.nodes[0].on = true;
    const rec = G.chainRecord({ ...c, tag: 0 });
    assert.equal(await model(), want([rec, zero]).model);
    assert.equal(await model(), C.songCost([rec, zero], undefined, { mono: 3 }).model); // nothing refused, no split: the heavy-song model too
    assert.equal(await js(`document.getElementById("cpu-num").textContent`), `${want([rec, zero]).model} / ${want([rec, zero]).budget} · ${want([rec, zero]).room} left`);
    // upload: the toggle is in the song header the worker packed
    await until(`!document.getElementById("upload").disabled`, "upload ready");
    const n0 = await js(`window.__packed.length`);
    await js(`document.getElementById("upload").click()`);
    await until(`/^uploaded/.test(document.getElementById("up-status").textContent)`, "uploaded", 60000, UP_STATUS);
    const hdr = Uint8Array.from(await js(`[...window.__packed[${n0}]]`));
    const h = G.parseSongHeader(hdr);
    assert.deepEqual([...h.chains[0]], [...rec]);
    assert.deepEqual([...h.chains[1]], [...zero]);
    assert.equal(h.mono, 3);
    assert.equal(h.chord.type, +(await js(`document.getElementById("chord-type").value`)), "the packed chord sound is the one shown");
    assert.ok(h.macros.every((r) => r.every((b) => !b)), "default macros: none packed");
    // a macro preset and a bake: throw (the echo send alone) leaves the filter free to bake; the meter counts it free; the upload carries both
    await js(`document.querySelector('.col4[data-i="0"] .macbtn').click()`);
    await js(`[...document.querySelectorAll("[aria-label='drums macro preset'] button")].find((b) => b.textContent === "throw").click()`);
    assert.equal(await js(`document.getElementById("mac-name").textContent`), "throw");
    assert.ok(await js(`document.querySelectorAll("#mac-legend dt").length`) > 0);
    const rip = C.macroPreset("throw", C.fromRecord(rec));
    assert.equal(await model(), want([rec, zero]).model);
    await js(`document.querySelector("[aria-label='drums filter bake']").click()`);
    const bk = C.stemBake(rec, rip, 1);
    assert.equal(bk.m, 1);
    assert.equal(await model(), want([bk.chain, zero]).model);
    assert.equal(await model(), C.songCost([bk.chain, zero], undefined, { mono: 3 }).model);
    assert.ok(await model() < want([rec, zero]).model, "the baked filter is free");
    assert.equal(await js(`document.querySelector("[aria-label='drums filter bake']").getAttribute("aria-pressed")`), "true");
    assert.equal(await js(`document.getElementById("bake-0").textContent`), `bake saves ${want([rec, zero]).model - want([bk.chain, zero]).model} cy`);
    await until(`!document.getElementById("upload").disabled`, "upload ready again");
    const n1 = await js(`window.__packed.length`);
    await js(`document.getElementById("upload").click()`);
    await until(`window.__packed.length > ${n1} && /^uploaded/.test(document.getElementById("up-status").textContent)`, "uploaded baked", 60000, UP_STATUS);
    const hb = G.parseSongHeader(Uint8Array.from(await js(`[...window.__packed[${n1}]]`)));
    assert.deepEqual([...hb.chains[0]], [...bk.chain]);
    assert.deepEqual([...hb.macros[0]], [...bk.mac]);
    assert.equal(hb.mono & 2, 2);
    { // a stem set apart: the row shows mixed, the meter costs each stem at its own rate
      await js(`[...document.querySelectorAll("[aria-label='drums lo-fi'] button")].find((b) => b.textContent === "24k").click()`);
      assert.equal(await js(`document.getElementById("lofi").value`), "mix");
      assert.equal(await model(), C.admit([bk.chain, zero], TUNE.defaults(), { lofi: [1, 0], mono: 3 }).model);
      assert.equal(await model(), C.songCost([bk.chain, zero], undefined, { lofi: [1, 0], mono: 3 }).model);
      await js(`[...document.querySelectorAll("#lofi + .hw-sel button")].find((b) => b.textContent === "off").click()`);
      assert.equal(await model(), want([bk.chain, zero]).model);
    }
    { // pan: a stem off center costs the pan's cycles; the knob reads its side in the header's steps
      const pk = (key) => js(`document.querySelector("[aria-label='drums pan']").dispatchEvent(new KeyboardEvent("keydown", { key: "${key}" }))`);
      await pk("ArrowRight");
      assert.equal(await js(`document.querySelector("[aria-label='drums pan'] em").textContent`), "r 1");
      assert.equal(await model(), C.admit([bk.chain, zero], TUNE.defaults(), { mono: 3, pan: [1 / 31, 0] }).model);
      assert.ok(await model() > want([bk.chain, zero]).model, "pan costs");
      await pk("ArrowLeft");
      assert.equal(await js(`document.querySelector("[aria-label='drums pan'] em").textContent`), "c");
      assert.equal(await model(), want([bk.chain, zero]).model);
    }
    // a refusal: the echo-verb on both stems, the one instance goes to drums (slot 1 first); vocals' stays off, shown as refused
    await js(`document.querySelector("[aria-label^='drums '][aria-label$=' bake'][aria-pressed='true']")?.click()`); // no bake: a baked echo-verb would leave the instance free
    await js(`document.querySelector("[aria-label='drums preset']").click()`);
    await js(`[...document.querySelectorAll("[aria-label='drums apply to'] button")].find((b) => b.textContent === "all stems").click()`); // the menu stays open
    await js(`[...document.querySelectorAll(".presetbar .menu .entry")].find((e) => e.querySelector("b").textContent === "dub echo").click()`);
    const g = C.apply(C.BUILTIN[0]);
    assert.equal(await model(), want([g, g]).model);
    assert.ok(await js(`document.querySelector('.col4[data-i="1"] .k.refused') !== null`), "a refused led");
    assert.match(await js(`document.querySelector('.col4[data-i="1"] .mod .note').textContent`), /^space is busy on drums: stays off$/);
    assert.match(await js(`document.getElementById("cpu-warn-t").textContent`), /vocals: space is busy on drums/);
    assert.equal(await js(`document.getElementById("cpu-warn").hidden`), false);
    // the type menu says why: the echo-verb refused on vocals with admit()'s reason, the other effects fit
    await js(`document.querySelector("[aria-label='vocals node 1 type']").click()`);
    const why = await js(`Object.fromEntries([...document.querySelectorAll(".menu .entry")].map((e) => [e.querySelector("b").textContent, [e.querySelector(".led").className, e.querySelector(".why")?.textContent]]))`);
    assert.equal(why["echo-verb"][1], "space is busy on drums: stays off · one on the device");
    for (const [t, [led, w]] of Object.entries(why)) if (t !== "take out" && t !== "echo-verb") { // the rest: free, or the room admit() says is short
      assert.equal(led === "led refused", /^(no room: \d+ wanted, \d+ left|\S+ is busy on drums: stays off) · /.test(w), `${t}: ${led} ${w}`);
    }    await js(`document.activeElement.dispatchEvent(new KeyboardEvent("keydown", { key: "Escape", bubbles: true }))`);
    assert.equal(await js(`document.activeElement.ariaLabel`), "vocals node 1 type");
  });
  await check("the macro target editor: custom copies the preset, targets edit through lit menus, the upload carries the record", async () => {
    await js(`document.querySelector('.col4[data-i="0"] .macbtn').click()`);
    const shown = await js(`document.querySelectorAll("#mac-legend dt").length`);
    await js(`[...document.querySelectorAll("[aria-label='drums macro preset'] button")].find((b) => b.textContent === "custom").click()`);
    assert.equal(await js(`document.querySelectorAll("#mac-edit .mt").length`), shown, "the preset's targets copied");
    assert.equal(await js(`document.querySelector("[aria-label='macro add target']").disabled`), shown >= 6);
    await js(`document.querySelector("[aria-label='macro target ${shown} take out']").click()`);
    assert.equal(await js(`document.querySelectorAll("#mac-edit .mt").length`), shown - 1);
    assert.equal(await js(`document.querySelectorAll("#mac-legend dt").length`), shown - 1, "the drawing follows");
    await js(`document.querySelector("[aria-label='macro add target']").click()`);
    await js(`document.querySelector("[aria-label='macro target 1 curve']").click()`);
    await js(`[...document.querySelectorAll("#mac-edit .menu .entry")].find((e) => e.querySelector("b").textContent === "step4").click()`);
    assert.equal(await js(`document.querySelector("[aria-label='macro target 1 curve'] .ro").textContent`), "step4");
    assert.equal(await js(`document.activeElement.ariaLabel`), "macro target 1 curve");
    await js(`document.querySelector("[aria-label='macro target 1 node']").click()`);
    await js(`[...document.querySelectorAll("#mac-edit .menu .entry")].find((e) => e.querySelector("b").textContent === "the stem").click()`);
    await js(`document.querySelector("[aria-label='macro target 1 param']").click()`);
    await js(`[...document.querySelectorAll("#mac-edit .menu .entry")].find((e) => e.querySelector("b").textContent === "echo send").click()`);
    assert.equal(await js(`document.querySelector("#mac-legend dd").textContent`), "echo send");
    await until(`!document.getElementById("upload").disabled`, "upload ready");
    const n0 = await js(`window.__packed.length`);
    await js(`document.getElementById("upload").click()`);
    await until(`window.__packed.length > ${n0} && /^uploaded/.test(document.getElementById("up-status").textContent)`, "uploaded custom", 60000, UP_STATUS);
    const m = G.parseSongHeader(Uint8Array.from(await js(`[...window.__packed[${n0}]]`))).macros[0], ts = C.macroList(m);
    assert.equal(m[0] & 5, 5, "custom, v2");
    assert.equal(ts.length, shown);
    assert.deepEqual([ts[0].kind, ts[0].param, ts[0].curve], [1, 1, 4]);
    assert.deepEqual([...ME.recordOf(ME.targetsOf(m))], [...m], "the editor reads back what it wrote");
  });

  await check("a fader with a stem sets its trim", async () => {
    await drag(0, 0.5, 0.95);
    const t = +(await js(`document.querySelector("#stems li input[type=number]").value`));
    assert.ok(t > 20, `drums trim ${t}`);
    assert.match(await js(`document.querySelector("#dev .fhit").getAttribute("aria-valuetext")`), /^\+\d+\.\d\d db$/);
  });

  await check("the preview: play runs the device's engine in the worklet, frames flow, the faders and keys go live, a knob reaches the engine, stop", async () => {
    await js(`import("/sp-1ll/preview.mjs").then((m) => { window.__pv = m.state; })`);
    // the transport's keys share one line: the four caps' tops, the four labels' tops (stop has no LED)
    const tops = await js(`["play", "stop", "loop", "rec"].map((id) => [...document.getElementById(id).querySelectorAll("b, span")].map((x) => Math.round(x.getBoundingClientRect().top * 10)))`);
    assert.ok(tops.every((t) => t.length === 2 && t[0] === tops[0][0] && t[1] === tops[0][1]), `key caps and labels in line: ${JSON.stringify(tops)}`);
    const mids = await js(`["play", "stop", "loop", "rec"].map((id) => { const r = document.getElementById(id).querySelector("b").getBoundingClientRect(); return r.left + r.width / 2; })`);
    assert.ok(mids.slice(2).every((m, i) => Math.abs(m - mids[i + 1] - (mids[1] - mids[0])) < 0.5), `the keys at one pitch: ${mids}`);
    const wtops = await js(`["wash-play", "wash-stop", "wash-back", "wash-fwd", "wash-slower", "wash-faster"].map((id) => [...document.getElementById(id).querySelectorAll("b, span")].map((x) => Math.round(x.getBoundingClientRect().top * 10)))`);
    assert.ok(wtops.every((t) => t.length === 2 && t[0] === wtops[0][0] && t[1] === wtops[0][1]), `the wash plate's transport: keys as the song plate's, caps and labels in line: ${JSON.stringify(wtops)}`);
    assert.equal(await js(`getComputedStyle(document.querySelector("#wash-play b")).width === getComputedStyle(document.querySelector("#play b")).width && document.getElementById("wash-play").className === document.getElementById("play").className`), true);
    assert.equal(new Set(await js(`[...document.querySelectorAll("#wash-pages button")].map((x) => Math.round(x.getBoundingClientRect().top * 10))`)).size, 1);
    await js(`document.getElementById("play").click()`);
    await until(`window.__pv().on && window.__pv().stat?.blocks > 200`, "engine blocks flowing", 60000);
    const a = await js(`({ blocks: window.__pv().stat.blocks, pos: window.__pv().pos, since: window.__pv().since })`);
    await sleep(600);
    const b = await js(`({ blocks: window.__pv().stat.blocks, pos: window.__pv().pos, since: window.__pv().since, model: window.__pv().stat.model, cap: window.__pv().stat.cap })`);
    assert.ok(b.blocks - a.blocks > 150 && b.pos > a.pos && b.since > a.since, `frames flow: ${JSON.stringify([a, b])}`);
    assert.ok(b.model > 0 && b.model <= b.cap, `the live model ${b.model} / ${b.cap}`);
    assert.equal(await js(`document.getElementById("play").getAttribute("aria-pressed")`), "true");
    assert.match(await js(`document.getElementById("cpu-label").textContent`), /^cpu live/);
    assert.equal(+(await js(`document.getElementById("cpu-num").dataset.model`)), (await js(`window.__pv().stat.model`)));
    assert.ok(await js(`document.getElementById("vu").dataset.peak.split(" ").some((p) => +p > 0)`), "the output meter moves");
    assert.match(await js(`document.getElementById("bar").textContent`), /^bar \d+ · beat \d$/);
    // the faders are the engine's now; the keys are live
    assert.equal(await js(`document.getElementById("fader-legend").textContent`), "level · live, as on the device");
    await drag(1, 0.9, 0.2);
    assert.equal(await js(`document.querySelectorAll("#dev .fhit")[1].ariaLabel`), "fader 2, live");
    assert.ok(+(await js(`document.querySelectorAll("#dev .fhit")[1].getAttribute("aria-valuenow")`)) < 400);
    assert.equal(await js(`[...document.querySelectorAll("#dev .khit")].filter((b) => !b.hidden).length`), 5);
    // the rocker's two sides, printed by the play key while previewing (clear of the brake, the meter and the keys); the keyboard plays them and the keys
    const rk = await js(`(() => { const r = (e) => e.getBoundingClientRect(), k = document.getElementById("rocker"), a = r(k), hit = (b) => !(b.right <= a.left || b.left >= a.right || b.bottom <= a.top || b.top >= a.bottom);
      return { shown: !k.hidden && a.width > 0, keys: [...k.querySelectorAll("button")].map((b) => b.textContent), over: [document.getElementById("brake"), document.getElementById("meter"), ...document.querySelectorAll("#dev .khit, #dev .fhit, #dev .glow")].filter((e) => hit(r(e))).map((e) => e.id || e.className) }; })()`);
    assert.deepEqual(rk, { shown: true, keys: ["rwd", "fwd"], over: [] });
    const kbd = (type, key) => js(`document.body.dispatchEvent(new KeyboardEvent("${type}", { key: "${key}", bubbles: true }))`);
    const pressed = () => js(`[...document.querySelectorAll("#rocker button")].map((b) => b.getAttribute("aria-pressed")).join(" ") + " " + document.querySelector('#dev .khit[data-key="track_2"]').classList.contains("down")`);
    await kbd("keydown", "."); await kbd("keydown", "2");
    assert.equal(await pressed(), "false true true");
    await kbd("keyup", "."); await kbd("keyup", "2"); await kbd("keydown", ","); 
    assert.equal(await pressed(), "true false false");
    await kbd("keyup", ",");
    assert.equal(await pressed(), "false false false");
    // a knob on vocals' first module: the chain goes to the engine as a new header, playback runs on
    const h0 = await js(`window.__pv().headers || 0`);
    await js(`(() => { const k = document.querySelector('.col4[data-i="1"] .mod .knob'); k.focus(); k.dispatchEvent(new KeyboardEvent("keydown", { key: "PageUp", bubbles: true })); })()`);
    await until(`(window.__pv().headers || 0) > ${h0}`, "the header reached the engine", 5000);
    assert.equal(await js(`window.__pv().reloaded`), 1, "one slot reloaded");
    assert.ok(await js(`window.__pv().on`));
    await js(`document.getElementById("stop").click()`);
    assert.equal(await js(`window.__pv().on`), false);
    // the set's function + track mode reaches the engine: hot cues (none set) refuse where a chord set would strike a chord
    const mode = (v) => js(`(() => { const l = [...document.querySelectorAll("#set-settings label")].find((x) => x.textContent === "function + track"), s = document.getElementById(l.htmlFor); s.value = ${JSON.stringify(v)}; s.dispatchEvent(new Event("change", { bubbles: true })); return s.value; })()`);
    assert.equal(await mode("hot cues"), "hot cues");
    const told = await js(`window.__pv().since`); // (the reports so far: the last one is the play before's)
    await js(`document.getElementById("play").click()`);
    await until(`window.__pv().on && window.__pv().since > ${told} && window.__pv().stat.blocks > 100`, "the engine plays the hot cue set", 60000);
    const m0 = await js(`({ model: window.__pv().stat.model, nacks: window.__pv().stat.nacks })`);
    await kbd("keydown", "f"); await kbd("keyup", "f"); await kbd("keydown", "1"); await sleep(300);
    const m1 = await js(`({ model: window.__pv().stat.model, nacks: window.__pv().stat.nacks, why: window.__pv().stat.nack.why })`);
    await kbd("keyup", "1"); await kbd("keydown", "f"); await kbd("keyup", "f");
    assert.deepEqual(m1, { model: m0.model, nacks: m0.nacks + 1, why: 9 }, "function + track 1 with no hot cue: nothing there, no chord");
    await js(`document.getElementById("stop").click()`);
    assert.equal(await mode(""), "");
    const st = await js(`window.__pv().stat.blocks`);
    await sleep(400);
    assert.equal(await js(`window.__pv().stat.blocks`), st, "stopped: no more blocks");
    assert.equal(await js(`document.getElementById("fader-legend").textContent`), "level · stem trim");
    assert.equal(await js(`[...document.querySelectorAll("#dev .khit")].filter((b) => !b.hidden).length`), 0);
    assert.equal(await js(`document.getElementById("rocker").hidden`), true);
    assert.equal(await js(`document.getElementById("pv-time").textContent.split(" / ")[0]`), "0:00.0");
    // play again with nothing changed: the kept image, not a second pack; presses while it packs wait for the one pack;
    // the bits changed: another image
    const click = (id) => js(`document.getElementById("${id}").click()`);
    // (a timeout says which wait, the song plate's line and the preview's state)
    const pvSeen = `(() => { const p = window.__pv(); return { bar: document.getElementById("bar").textContent, on: p.on, busy: p.busy, pos: p.pos, frames: p.frames, blocks: p.stat?.blocks, playing: p.stat?.playing }; })()`;
    const playing = (what) => until(`window.__pv().on && !window.__pv().busy`, `playing again (${what})`, 60000, pvSeen);
    await js(`window.__img = window.__pv().image`);
    await click("play"); await playing("after a stop");
    assert.equal(await js(`window.__pv().image === window.__img`), true, "play after stop: the kept image");
    // stop with the audio thread's reports still on their way: the task is held 150 ms first, so reports of the playing
    // song are waiting when stop is pressed, and they come in after it. The time stays at the start (the page of
    // before took them as the song's place: '0:00.5' after a stop)
    await until(`window.__pv().pos > 4800`, "the song under way", 20000, pvSeen);
    await js(`(() => { const t = performance.now(); while (performance.now() - t < 150); document.getElementById("stop").click(); })()`);
    await sleep(300);
    assert.deepEqual(await js(`[window.__pv().pos, document.getElementById("pv-time").textContent.split(" / ")[0]]`), [0, "0:00.0"], "reports that come in after a stop are not the song's place");
    // a seek while the play is on its way (the song being packed): the song starts at the sought place (it started
    // where play was pressed, and the place shown went back there)
    { const half = await js(`import("/sp-1ll/preview.mjs").then((m) => { const f = Math.round(m.state().frames / 2); window.__since = m.state().since; document.getElementById("play").click(); m.seek(f); return f; })`);
      await playing("a seek while it packs");
      await until(`window.__pv().since > window.__since + 2`, "reports of the new start", 20000, pvSeen);
      const pos = await js(`window.__pv().pos`);
      assert.ok(pos >= half && pos < half + 3 * 48000, `a seek while the play was on its way: the song at ${pos}, sought ${half}`);
      await click("stop"); }
    await js(`(() => { const x = document.getElementById("bits"); x.dataset.was = x.dataset.was || x.value; x.value = "8"; x.dispatchEvent(new Event("change")); })()`);
    await click("play"); await click("stop"); await click("play"); await playing("the bits changed");
    assert.equal(await js(`window.__pv().image === window.__img`), false, "an option changed: a new image");
    await js(`window.__img = window.__pv().image`);
    await click("stop"); await click("play"); await click("stop"); await click("play"); await playing("presses in a row");
    assert.equal(await js(`window.__pv().image === window.__img`), true, "presses in a row: the kept image");
    await click("stop");
    // stop pressed while the audio comes up for a play (here the audio made slow to come: 200 ms): it stays stopped
    await js(`(async () => { const wait = (ms) => new Promise((r) => setTimeout(r, ms)), resume = AudioContext.prototype.resume;
      window.__late = null;
      AudioContext.prototype.resume = function () { return resume.call(this).then(() => wait(200)); };
      document.getElementById("play").click(); await wait(50);
      document.getElementById("stop").click(); await wait(600);
      AudioContext.prototype.resume = resume;
      window.__late = { on: window.__pv().on, bar: document.getElementById("bar").textContent }; })()`);
    await until(`window.__late`, "the late stop's outcome", 5000);
    assert.deepEqual(await js(`window.__late`), { on: false, bar: "stopped" }, "a stop while the audio comes up");
    // play after a stop when only the note track is another (a stem's analysis lands long after the song is there): the
    // kept image with the new notes put in, no second pack; the same notes again: the first image, byte for byte
    { const pick = (id, v) => js(`(() => { const x = document.getElementById("${id}"); x.value = "${v}"; x.dispatchEvent(new Event("change")); })()`);
      const was = await js(`["chord-type", "nt-mode"].map((id) => document.getElementById(id).value)`);
      const sum = `((b) => { let h = 0; for (let i = 0; i < b.length; i++) h = (h * 31 + b[i]) >>> 0; return h; })(window.__pv().image)`;
      const play = async (what, first = "") => {
        await js(`${first} document.getElementById("play").click()`);
        await until(`window.__pv().on && !window.__pv().busy`, `playing (${what})`, 60000);
        const r = await js(`(() => { const p = window.__pv(), d = new DataView(p.image.buffer); return { key: p.key, blocks: p.image.length / 512, notes: d.getUint16(496, true), sum: ${sum}, packs: window.__packed.length }; })()`);
        await js(`document.getElementById("stop").click()`);
        await until(`!window.__pv().on`, "stopped");
        return r;
      };
      await pick("chord-type", 3); await pick("nt-mode", "pitched");
      await until(`/stems? analyzed/.test(document.getElementById("nt-status").textContent)`, "the note track analyzed", 30000);
      const b = await play("with the note track");
      assert.ok(b.notes > 0, `a note track in the image: ${JSON.stringify(b)}`);
      // (re-analyze: the stems' analyses are gone until they land again; play pressed in the same task packs with none)
      const c = await play("no analysis yet", `document.getElementById("nt-run").click();`);
      assert.deepEqual([c.packs, c.notes, c.blocks, c.key !== b.key], [b.packs, 0, b.blocks - b.notes, true], `the note track taken out of the kept image, nothing packed: ${JSON.stringify(c).slice(-90)}`);
      await until(`/stems? analyzed/.test(document.getElementById("nt-status").textContent)`, "analyzed again", 30000);
      const d = await play("the analysis landed");
      assert.deepEqual([d.packs, d.notes, d.blocks, d.sum, d.key], [b.packs, b.notes, b.blocks, b.sum, b.key], "and put back: the first image, nothing packed");
      await pick("nt-mode", was[1]); await pick("chord-type", was[0]); }
    await js(`(() => { const x = document.getElementById("bits"); x.dataset.was = x.dataset.was || x.value; x.value = x.dataset.was; x.dispatchEvent(new Event("change")); })()`);
  });

  // what the two wash checks leave when they pass, for when one stops half way: the audition stopped, a fresh wash
  // (4 levels, bake off), the upload's lo-fi and bits as at the start; and the short song the checks after them use
  const washAsNew = async () => {
    await js(`document.getElementById("wash-stop").click()`);
    await until(`!window.__wp || !window.__wp().on`, "the audition stopped");
    await js(`document.getElementById("wash-reset-all").click()`);
    for (const [id, t] of [["lofi", "24k"], ["bits", "12"]]) await js(`[...document.querySelectorAll("#${id} + .hw-sel button")].find((b) => b.textContent === "${t}").click()`);
  };
  const shortSong = async () => {
    while (await js(`!!document.querySelector("#stems button.rm")`)) await js(`document.querySelector("#stems button.rm").click()`);
    // (with a file that won't decode in the same drop: left out and said, the two good ones loaded and listed)
    await cdp("DOM.setFileInputFiles", { nodeId: (await cdp("DOM.querySelector", { nodeId: (await cdp("DOM.getDocument")).root.nodeId, selector: "#files" })).nodeId, files: [wav, path.join(FOLDER, "broken.wav"), vox] });
    await until(`/^2 stems/.test(document.getElementById("stem-status").textContent)`, "the short song back", 60000);
  };
  await check("the wash: the sand view in three values, a device at its minimum leaves the stream alone and a raised one changes it, the funnel at any width; one device a page; the audition plays across pages, scene keys; the upload carries the bakes", async () => {
    await js(`import("/sp-1ll/washpanel.mjs").then((m) => { window.__wp = m.state; window.__wd = m.devices; window.__wf = m.fast; window.__ww0 = m.wash; })`);
    const setv = (id, v) => js(`(() => { const x = document.getElementById("${id}"); x.value = ${v}; x.dispatchEvent(new Event("change")); })()`);
    const page = (d) => js(`[...document.querySelectorAll("#wash-pages button")].find((b) => b.textContent === "${d}").click()`);
    assert.deepEqual(await js(`[...document.querySelectorAll("#wash-pages button")].map((b) => b.textContent + b.getAttribute("aria-pressed"))`), ["washtrue", "ringfalse", "colorfalse", "spacefalse", "moversfalse"]);
    assert.equal(await js(`getComputedStyle(document.getElementById("wash-sand")).imageRendering`), "pixelated");
    // the picture: per window (wash, ring, color, space) the lit cells inside the frame: [count, those over 2 cells off the center column]; the colors in it; fun: lit cells in the funnel's rows
    const sand = () => js(`(() => { const c = document.getElementById("wash-sand"), W = c.width, H = c.height, d = c.getContext("2d").getImageData(0, 0, W, H).data, col = new Set(), win = [0, 1, 2, 3].map(() => [0, 0, 0]);
      const f = Math.round(H * 0.06), wn = Math.floor((H - 2 * f) / 4), gap = Math.max(2, Math.round(wn / 16)), mid = W >> 1; let all = 0, fun = 0;
      for (let y = 0; y < H; y++) for (let x = 0; x < W; x++) { const i = 4 * (y * W + x); fun += y < f && d[i] + d[i + 1] + d[i + 2] > 0; col.add(d[i] + " " + d[i + 1] + " " + d[i + 2]);
        const k = Math.floor((y - 2 * f) / wn), yy = y - 2 * f - k * wn; if (k >= 0 && k < 4 && yy !== gap && yy !== gap + 1 && yy !== wn - 1 - gap && yy !== wn - 2 - gap && x >= 4 && x < W - 4 && d[i] + d[i + 1] + d[i + 2]) { win[k][0]++; win[k][1] += Math.abs(x - mid) > 2; if (Math.abs(x - mid) > 2) win[k][2] = Math.max(win[k][2], d[i] + d[i + 1] + d[i + 2]); all++; } }
      return { col: [...col], win, all, fun, f, W, H, led: getComputedStyle(c).getPropertyValue("--led-rgb").trim() }; })()`);
    // the view is the plate's width, a cell a pixel, over the device's pages; the page does not run over sideways, wide or narrow
    const lay = () => js(`(() => { const r = (id) => document.getElementById(id).getBoundingClientRect(), c = r("wash-sand"), p = r("wash");
      return { cw: c.width, ch: c.height, cells: [document.getElementById("wash-sand").width, document.getElementById("wash-sand").height], pw: p.width, above: c.bottom <= r("wash-pages").top && c.bottom <= r("wash-top").top,
        over: document.documentElement.scrollWidth - document.documentElement.clientWidth, out: [...document.querySelectorAll("#wash *")].filter((e) => e.getBoundingClientRect().right > p.right + 0.5 && e.getBoundingClientRect().width).length,
        rows: new Set([...document.querySelectorAll("#wash-fields .row")].map((e) => Math.round(e.getBoundingClientRect().top))).size,
        cols: [...document.querySelectorAll("#wash-fields .row")].map((e) => +(e.getBoundingClientRect().left - document.querySelector("#wash-fields .row").getBoundingClientRect().left).toFixed(1)),
        wide: [...document.querySelectorAll("#wash *")].filter((e) => e.getBoundingClientRect().right > p.right + 0.5 && e.getBoundingClientRect().width).slice(0, 8).map((e) => e.tagName + "#" + e.id + "." + e.className + " " + Math.round(e.getBoundingClientRect().right) + "/" + Math.round(p.right)) }; })()`);
    const l0 = await lay(), WASH0 = await js(`window.__ww0()`);
    assert.ok(l0.above && l0.cw > l0.pw - 40 && l0.cells[0] === Math.round(l0.cw) && l0.cells[1] === l0.ch && l0.over <= 0 && l0.out === 0 && l0.rows === 1, `the wash plate's layout (the knobs' six named groups on one row at this width): ${JSON.stringify(l0)}`);
    // the knobs: six named groups in the order given, a knob 68 px, 28 px between two groups, the layers picker a cell of two
    assert.deepEqual(await js(`[...document.querySelectorAll("#wash-fields .kgn > .engr")].map((l) => l.textContent)`), ["grains", "how it reads the song", "memory", "pitch", "thickness", "level trim"]);
    assert.deepEqual(await js(`[...document.querySelectorAll("#wash-fields label")].map((l) => l.textContent)`), ["size", "density", "spread", "scan", "head", "drift", "reverse", "feedback", "keep", "memory", "octaves", "pitch", "tone", "layers", "gain"]);
    assert.deepEqual(l0.cols, [0, 68, 136, 232, 300, 368, 436, 532, 600, 668, 764, 832, 900, 996, 1160], "one pitch in a group");
    assert.deepEqual(await js(`[...document.querySelectorAll("#wash .sec")].map((h) => h.textContent)`), ["1 · listen", "2 · what goes in", "3 · how deep (the device's fader)", "4 · the deep sound (the curve in 3 fills the levels between the two sounds)", "5 · keep it"]);
    assert.deepEqual(await js(`[...document.querySelectorAll("#wash-bake button")].map((b) => b.textContent + b.getAttribute("aria-pressed"))`), ["offtrue", "onfalse"], "bake: a choice of two, off");
    assert.deepEqual(await js(`[...document.querySelectorAll("#wash-layers button")].map((b) => b.textContent + b.getAttribute("aria-pressed"))`), [1, 2, 3, 4].map((n) => `${n}${n === WASH0.levels[3].layers}`), "the layers picker: a dot a choice, the deep sound's lit");
    // the sections in working order: listen (the transport), what goes in (the group a column a stem, named once) beside how deep (the levels, the fader), the sound, keep it (the presets, bake)
    assert.equal(await js(`document.querySelector("#wash-top .keys").firstElementChild.textContent`), "preset");
    assert.equal(await js(`document.querySelector("label[for=wash-levels]").textContent`), "levels");
    assert.equal(new Set(await js(`["wash-preset-save", "wash-reset", "wash-reset-all"].map((id) => Math.round(document.getElementById(id).getBoundingClientRect().top))`)).size, 1);
    assert.deepEqual(await js(`[...document.querySelectorAll("#wash-group > .engr")].map((e) => e.textContent)`), ["drums", "vocals", "in the wash", "mute · listening only"]);
    assert.deepEqual(await js(`[0, 1].map((i) => { const c = (e) => { const r = e.getBoundingClientRect(); return r.left + r.width / 2; }; return Math.round(c(document.getElementById("wash-g" + i).nextElementSibling) - c(document.getElementById("wash-m" + i))); })`), [0, 0], "a column a stem");
    // a stem's amount in the wash, a knob a stem: a fresh wash has the drums (and a bass) out and the others all in
    // (fresh: no amounts yet; those of the songs before are kept with the wash, by the stem's place)
    await js(`import("/sp-1ll/washpanel.mjs").then((m) => { const w = m.wash(); w.amt = null; w.group = 0; m.show(); })`);
    assert.deepEqual(await js(`[window.__ww0().amt, window.__ww0().group]`), [[0, 255], 2]);
    await setv("wash-g1", 0);
    assert.deepEqual(await js(`[window.__ww0().amt, window.__ww0().group]`), [[0, 0], 0]);
    // the cut curve: a graph over the stems' columns, as wide as four of them; a fresh wash has the low cut knob of before as
    // six points; a point dragged: the wash has it, the line is another, a bake of the wash is other bytes; it stops where
    // its neighbor is 24 dB an octave off; the line goes through the points; the arrows; a double click on the graph is a
    // point more, on a point one less; the join
    { const cutNow = () => js(`import("/sp-1ll/wash.mjs").then(async (m) => { const c = document.getElementById("wash-cut"), d = c.getContext("2d").getImageData(0, 0, c.width, c.height).data, w = window.__ww0();
        const sum = (x, step) => { let h = 0; for (let i = 0; i < x.length; i += step) h = (h * 31 + x[i]) >>> 0; return h; };
        window.__cutEng ||= await m.washEngine(await (await fetch("/sp-1ll/render.wasm")).arrayBuffer());
        const song = Int16Array.from({ length: 2 * 12000 }, (_, i) => Math.round(8000 * Math.sin(i * 0.011) + 6000 * Math.sin(i * 0.31)));
        return { cut: m.cutOf(w), own: !!w.cut, line: sum(d, 4), bake: sum(m.renderBakes(window.__cutEng, w, song, 1)[0], 1), read: document.getElementById("wash-cut-read").textContent,
          holds: document.querySelectorAll("#wash-cut-box .cp").length, wide: Math.round(c.getBoundingClientRect().width), cols: Math.round(document.getElementById("wash-group").getBoundingClientRect().width),
          join: [...document.querySelectorAll("#wash-cut-join button")].map((b) => b.textContent + b.getAttribute("aria-pressed")).join(" ") }; })`);
      const hold = (i) => js(`(() => { const h = document.querySelectorAll("#wash-cut-box .cp")[${i}]; h.scrollIntoView({ block: "center" }); const b = h.getBoundingClientRect(); return [b.x + b.width / 2, b.y + b.height / 2]; })()`);
      const mouse = (type, x, y, more = {}) => cdp("Input.dispatchMouseEvent", { type, x, y, button: "left", buttons: type === "mouseReleased" ? 0 : 1, clickCount: 1, ...more });
      await until(`!!document.getElementById("wash-cut").getContext("2d").getImageData(0, 0, 400, 96).data.some((v, i) => i % 4 === 2 && v > 250)`, "the line drawn");
      await js(`Promise.all([import("/sp-1ll/wash.mjs"), import("/sp-1ll/washpanel.mjs")]).then(([m, p]) => { window.__ww0().cut = m.cutDef(); p.show(); })`);
      const a = await cutNow();
      assert.deepEqual([a.cut.join, a.cut.pts.length, Math.round(a.cut.pts[0].hz), Math.round(a.cut.pts[5].hz), a.cut.pts[5].db, a.holds, a.join], ["linear", 6, 20, 724, 0, 6, "steppedfalse lineartrue curvedfalse"], JSON.stringify(a));
      assert.equal(a.wide, a.cols, "the graph is as wide as the group");
      assert.equal(await js(`document.getElementById("wash-lowcut")`), null, "the low cut knob is gone");
      // the line the graph draws against the line the points and the join are (wash.mjs cutLine): the lit rows of each column clear of the points' squares, the worst of them in dB
      const lineOff = (cut) => js(`import("/sp-1ll/wash.mjs").then((m) => { const c = document.getElementById("wash-cut"), g = c.getContext("2d"), span = c.width - 11, cut = ${JSON.stringify(cut)};
        const cols = cut.pts.map((p) => 5 + Math.round(Math.log(p.hz / 20) / Math.log(1000) * span)); let worst = 0;
        for (let x = 5; x <= 5 + span; x++) { if (cols.some((q) => Math.abs(q - x) < 7)) continue;
          const want = m.cutLine(cut, 20 * 1000 ** ((x - 5) / span)), d = g.getImageData(x, 0, 1, 96).data, lit = []; for (let y = 0; y < 96; y++) if (d[4 * y + 2] > 250) lit.push(-48 * (y - 5) / 85);
          if (want > -44 && lit.length) worst = Math.max(worst, Math.min(...lit.map((v) => Math.abs(v - want)))); }
        return worst; })`);
      const [x, y] = await hold(5);
      await mouse("mousePressed", x, y);
      // (the light of the 9 x 9 dots around a point's place on the graph)
      const light = (i) => js(`(() => { const c = document.getElementById("wash-cut"), b = c.getBoundingClientRect(), h = document.querySelectorAll("#wash-cut-box .cp")[${i}].getBoundingClientRect();
        const d = c.getContext("2d").getImageData(Math.round(h.x + h.width / 2 - b.left) - 4, Math.round(h.y + h.height / 2 - b.top) - 4, 9, 9).data; let sum = 0; for (let k = 2; k < d.length; k += 4) sum += d[k]; return sum; })()`);
      assert.ok(await light(5) > 3 * await light(1), `the point in the hand is the bright one: ${await light(5)} to another's ${await light(1)}`);
      for (let k = 1; k <= 5; k++) await mouse("mouseMoved", x + 12 * k, y + 6 * k);
      await mouse("mouseReleased", x + 60, y + 30);
      const b = await cutNow();
      assert.ok(b.cut.pts[5].hz > a.cut.pts[5].hz * 1.5 && b.cut.pts[5].hz < 4000 && b.cut.pts[5].db < -10 && b.cut.pts[5].db > -24 && b.own, `the point dragged right and down: ${JSON.stringify(b.cut.pts)}`);
      assert.ok(b.line !== a.line && b.bake !== a.bake, "the line moved and the bake is other bytes");
      assert.match(b.read, /^point 6: [\d.]+( k)? hz · -\d+\.\d db$/);
      // the fifth point dragged far down: it stops 24 dB an octave from the nearer neighbor, and the line is still on the points
      const [x4, y4] = await hold(4);
      await mouse("mousePressed", x4, y4);
      for (let k = 1; k <= 5; k++) await mouse("mouseMoved", x4, y4 + 14 * k);
      await mouse("mouseReleased", x4, y4 + 70);
      const far = await cutNow(), slope = (p, q) => Math.abs(p.db - q.db) / Math.log2(q.hz / p.hz);
      assert.ok(far.cut.pts[4].db < b.cut.pts[4].db - 10 && far.cut.pts[4].db > -40 && Math.abs(Math.max(slope(far.cut.pts[3], far.cut.pts[4]), slope(far.cut.pts[4], far.cut.pts[5])) - 24) < 0.01, `the point stops where the line can follow: ${JSON.stringify(far.cut.pts)}`);
      await js(`document.activeElement.blur()`);
      { const worst = await lineOff(far.cut); assert.ok(worst < 2.6, `the line drawn is on the points' line: ${worst.toFixed(1)} dB off at most (2 dB and a row)`); }
      await js(`(() => { const h = document.querySelectorAll("#wash-cut-box .cp")[4]; for (const key of ["ArrowUp", "ArrowUp", "ArrowLeft"]) h.dispatchEvent(new KeyboardEvent("keydown", { key })); })()`);
      const c = await cutNow();
      assert.ok(Math.abs(c.cut.pts[4].db - far.cut.pts[4].db - 2) <= 0.5 && Math.abs(c.cut.pts[4].hz / far.cut.pts[4].hz - 2 ** (-1 / 12)) < 1e-6 && c.bake !== far.bake, `the arrows: 2 dB up (to the half dB), a semitone down: ${JSON.stringify(c.cut.pts)}`);
      // six points are the most: no seventh; one taken away (a double click on it), then a double click on the graph at 3 kHz: a point there, on the line
      await js(`(() => { const g = document.getElementById("wash-cut"), r = g.getBoundingClientRect(); g.dispatchEvent(new MouseEvent("dblclick", { bubbles: true, clientX: r.left + 5 + (r.width - 11) * Math.log(3000 / 20) / Math.log(1000), clientY: r.top + 40 })); })()`);
      assert.equal((await cutNow()).holds, 6, "six points are the most");
      await js(`document.querySelectorAll("#wash-cut-box .cp")[1].dispatchEvent(new MouseEvent("dblclick", { bubbles: true }))`);
      await js(`(() => { const g = document.getElementById("wash-cut"), r = g.getBoundingClientRect(); g.dispatchEvent(new MouseEvent("dblclick", { bubbles: true, clientX: r.left + 5 + (r.width - 11) * Math.log(3000 / 20) / Math.log(1000), clientY: r.top + 40 })); })()`);
      const d = await cutNow();
      assert.ok(d.holds === 6 && Math.abs(d.cut.pts[5].hz / 3000 - 1) < 0.05 && Math.abs(d.cut.pts[5].db - c.cut.pts[5].db) <= 1, `a point more, where the line was: ${JSON.stringify(d.cut.pts)}`);
      // the new point 12 dB down, then the joins: three lines, three bakes
      await js(`(() => { const h = document.querySelectorAll("#wash-cut-box .cp")[5]; for (let k = 0; k < 12; k++) h.dispatchEvent(new KeyboardEvent("keydown", { key: "ArrowDown" })); })()`);
      const d2 = await cutNow();
      await js(`[...document.querySelectorAll("#wash-cut-join button")].find((q) => q.textContent === "stepped").click()`);
      const e = await cutNow();
      await js(`[...document.querySelectorAll("#wash-cut-join button")].find((q) => q.textContent === "curved").click()`);
      const e2 = await cutNow();
      assert.ok(e.join === "steppedtrue linearfalse curvedfalse" && e.cut.join === "stepped" && new Set([d2.line, e.line, e2.line]).size === 3 && new Set([d2.bake, e.bake, e2.bake]).size === 3 && d2.bake !== d.bake, "the joins: three lines, three bakes");
      assert.equal(await js(`(() => { const k = document.getElementById("wash-cut-keys").firstElementChild.getBoundingClientRect(), j = document.getElementById("wash-cut-join").getBoundingClientRect(); return k.height < 1.5 * j.height; })()`), true, "the join's name and its three choices on one line");
      for (let k = 0; k < 6; k++) await js(`document.querySelectorAll("#wash-cut-box .cp")[1].dispatchEvent(new MouseEvent("dblclick", { bubbles: true }))`); // (two are the fewest)
      assert.equal((await cutNow()).holds, 2);
      // back to a fresh wash's curve: the first line and the first bake again
      await js(`Promise.all([import("/sp-1ll/wash.mjs"), import("/sp-1ll/washpanel.mjs")]).then(([m, p]) => { window.__ww0().cut = m.cutDef(); p.show(); })`);
      const z = await cutNow();
      assert.deepEqual([z.line, z.bake, z.cut], [a.line, a.bake, a.cut], "the curve back: the same line, the same bake"); }
    // the depth curve: the same graph in "how deep", as wide as its column; a fresh wash's is two points (the first level the
    // shallow sound, the last the deep one); a point dragged, the arrows, a point more and less, the join: the levels are
    // filled from it each time; "knobs edit" picks which of the two sounds the knobs are; a wash kept as levels set one
    // by one keeps them until something is changed
    { const depNow = () => js(`import("/sp-1ll/wash.mjs").then((m) => { const w = window.__ww0(), c = document.getElementById("wash-dep");
        return { depth: w.depth, sizes: w.levels.map((l) => l.size), ends: [w.shallow.size, w.deep.size], holds: document.querySelectorAll("#wash-dep-box .cp").length, read: document.getElementById("wash-dep-read").textContent,
          wide: Math.round(c.getBoundingClientRect().width), col: Math.round(document.getElementById("wash-fad").getBoundingClientRect().width), filled: JSON.stringify(m.fillLevels(w)) === JSON.stringify(w.levels),
          join: [...document.querySelectorAll("#wash-dep-join button")].map((b) => b.textContent + b.getAttribute("aria-pressed")).join(" "), ends2: [...document.querySelectorAll("#wash-ends button")].map((b) => b.textContent + b.getAttribute("aria-pressed")).join(" "),
          sound: document.getElementById("wash-sound").textContent, size: +document.getElementById([...document.querySelectorAll("#wash-fields label")].find((q) => q.textContent === "size").htmlFor).value, hand: document.getElementById("wash-hand").textContent }; })`);
      const holdAt = (i) => js(`(() => { const h = document.querySelectorAll("#wash-dep-box .cp")[${i}]; h.scrollIntoView({ block: "center" }); const b = h.getBoundingClientRect(); return [b.x + b.width / 2, b.y + b.height / 2]; })()`);
      const mouse = (type, x, y) => cdp("Input.dispatchMouseEvent", { type, x, y, button: "left", buttons: type === "mouseReleased" ? 0 : 1, clickCount: 1 });
      const size = (v) => js(`(() => { const x = document.getElementById([...document.querySelectorAll("#wash-fields label")].find((q) => q.textContent === "size").htmlFor); x.value = ${v}; x.dispatchEvent(new Event("change")); })()`);
      await js(`document.getElementById("wash-reset-all").click()`);
      const a = await depNow();
      assert.deepEqual([a.depth, a.holds, a.join, a.ends2, a.filled, a.sizes], [{ join: "linear", pts: [{ x: 0.25, y: 0 }, { x: 1, y: 1 }] }, 2, "steppedfalse lineartrue curvedfalse", "shallow soundfalse deep soundtrue", true, [110, 145, 180, 215]], JSON.stringify(a));
      assert.equal(a.wide, a.col, "the graph is as wide as its column");
      assert.match(a.sound, /^4 · the deep sound/); assert.equal(a.size, 215);
      // the first point dragged right and up: level 1 is no longer the shallow sound itself, the levels follow the curve
      const [x, y] = await holdAt(0);
      await mouse("mousePressed", x, y);
      for (let k = 1; k <= 4; k++) await mouse("mouseMoved", x + 20 * k, y - 8 * k);
      await mouse("mouseReleased", x + 80, y - 32);
      const b = await depNow();
      assert.ok(b.depth.pts[0].x > a.depth.pts[0].x + 0.05 && b.depth.pts[0].y > 0.2 && b.depth.pts[0].y < 0.6 && b.filled && b.sizes[0] > 125 && b.sizes[3] === 215, `the point dragged: ${JSON.stringify(b)}`);
      assert.match(b.read, /^point 1: fader \d+ % · \d+ % of the way to the deep sound$/);
      await js(`(() => { const h = document.querySelectorAll("#wash-dep-box .cp")[0]; for (const key of ["ArrowDown", "ArrowDown", "ArrowLeft"]) h.dispatchEvent(new KeyboardEvent("keydown", { key })); })()`);
      const c = await depNow();
      assert.ok(Math.abs(c.depth.pts[0].y - (b.depth.pts[0].y - 0.04)) < 1e-9 && Math.abs(c.depth.pts[0].x - (b.depth.pts[0].x - 0.01)) < 1e-9 && c.filled && c.sizes[0] < b.sizes[0], `the arrows: ${JSON.stringify(c.depth.pts)}`);
      // a double click on the graph: a point more, on the curve (the levels stay); on it: gone; the join: other levels
      await js(`(() => { const g = document.getElementById("wash-dep"), r = g.getBoundingClientRect(); g.dispatchEvent(new MouseEvent("dblclick", { bubbles: true, clientX: r.left + 5 + (r.width - 11) * 0.8, clientY: r.top + 40 })); })()`);
      const d = await depNow();
      assert.ok(d.holds === 3 && Math.abs(d.depth.pts[1].x - 0.8) < 0.011 && d.sizes.every((v, i) => Math.abs(v - c.sizes[i]) <= 1), `a point more, on the curve: ${JSON.stringify(d)}`);
      await js(`[...document.querySelectorAll("#wash-dep-join button")].find((q) => q.textContent === "stepped").click()`);
      const e = await depNow();
      assert.ok(e.join === "steppedtrue linearfalse curvedfalse" && e.depth.join === "stepped" && e.filled && JSON.stringify(e.sizes) !== JSON.stringify(d.sizes), `the join: other levels: ${e.sizes} from ${d.sizes}`);
      await js(`document.querySelectorAll("#wash-dep-box .cp")[1].dispatchEvent(new MouseEvent("dblclick", { bubbles: true }))`);
      await js(`document.querySelectorAll("#wash-dep-box .cp")[1].dispatchEvent(new MouseEvent("dblclick", { bubbles: true }))`); // (two are the fewest)
      assert.equal((await depNow()).holds, 2);
      // knobs edit: the shallow sound's knobs; one turned: the shallow sound, and the levels from it
      await js(`document.getElementById("wash-reset-all").click()`);
      await js(`[...document.querySelectorAll("#wash-ends button")][0].click()`);
      const f = await depNow();
      assert.deepEqual([f.ends2, f.size], ["shallow soundtrue deep soundfalse", 110]); assert.match(f.sound, /^4 · the shallow sound/);
      await size(50);
      const g = await depNow();
      assert.deepEqual([g.ends, g.sizes, g.filled], [[50, 215], [50, 105, 160, 215], true], "the shallow sound's knob: the levels from it to the deep sound");
      // a wash kept as levels, one set by hand: they stay (and it says so) until a knob is turned
      await js(`import("/sp-1ll/washpanel.mjs").then((p) => { const w = window.__ww0(); w.levels[1].size = 7; for (const k of ["depth", "shallow", "deep"]) delete w[k]; p.show(); })`);
      const h = await depNow();
      assert.ok(h.sizes[1] === 7 && /set one by one/.test(h.hand) && !h.filled, `levels set by hand are kept: ${JSON.stringify(h)}`);
      // the join that is already lit pressed (the depth's and the cut's): nothing changes, the levels stay; the status line says nothing of them
      const status = () => js(`document.getElementById("wash-status").textContent`);
      for (const id of ["wash-dep-join", "wash-cut-join"]) await js(`[...document.querySelectorAll("#${id} button")].find((q) => q.getAttribute("aria-pressed") === "true").click()`);
      const h2 = await depNow();
      assert.deepEqual([h2.sizes, h2.hand, h2.join, h2.depth], [h.sizes, h.hand, h.join, h.depth], "the lit join pressed: the levels set by hand stay");
      assert.doesNotMatch(await status(), /set one by one/);
      await size(60);
      const i = await depNow();
      assert.ok(i.filled && i.hand === "" && i.sizes[1] !== 7, `a knob turned: filled from the curve: ${JSON.stringify(i)}`);
      assert.match(await status(), /^the levels set one by one are gone: this change filled them from the curve\.$/);
      // another join: a real change, it gives them up too, and says so
      await js(`import("/sp-1ll/washpanel.mjs").then((p) => { const w = window.__ww0(); w.levels[1].size = 7; for (const k of ["depth", "shallow", "deep"]) delete w[k]; p.state().note = ""; p.show(); })`);
      assert.doesNotMatch(await status(), /set one by one/);
      await js(`[...document.querySelectorAll("#wash-dep-join button")].find((q) => q.getAttribute("aria-pressed") !== "true").click()`);
      const j = await depNow();
      assert.ok(j.filled && j.hand === "" && j.sizes[1] !== 7, `another join: filled from the curve: ${JSON.stringify(j)}`);
      assert.match(await status(), /^the levels set one by one are gone/);
      await js(`document.getElementById("wash-reset-all").click()`);
      assert.doesNotMatch(await status(), /set one by one/, "reset all: another wash, the line is gone");
      await js(`document.getElementById("wash-reset-all").click()`);
      assert.match((await depNow()).sound, /^4 · the shallow sound/); await js(`[...document.querySelectorAll("#wash-ends button")][1].click()`); }
    // the wash fader: the device's fader 2, the depth graph's bottom edge; its stops under it (dry, then the levels at k / n); the knobs are a sound's, not a level's
    assert.match(await js(`document.getElementById("wash-fad-name").textContent`), /fader 2 with function held/);
    const stops = () => js(`[...document.querySelectorAll("#wash-stops button")].map((b) => b.textContent + ":" + b.getAttribute("aria-pressed"))`);
    await setv("wash-fader", 255);
    assert.deepEqual(await stops(), ["dry:false", "1:false", "2:false", "3:false", "4:true"]);
    assert.equal(await js(`document.getElementById("wash-fields").getAttribute("aria-label")`), "the deep sound");
    await setv("wash-fader", 96); // between 1 and 2: the upper is shown and full, the lower dim
    assert.deepEqual(await stops(), ["dry:false", "1:mixed", "2:true", "3:false", "4:false"]);
    assert.equal(await js(`document.getElementById("wash-fields").getAttribute("aria-label")`), "the deep sound", "the fader does not change what the knobs edit");
    assert.notEqual(await js(`getComputedStyle(document.querySelectorAll("#wash-stops button")[1], "::before").backgroundColor`), await js(`getComputedStyle(document.querySelectorAll("#wash-stops button")[2], "::before").backgroundColor`));
    await js(`document.querySelectorAll("#wash-stops button")[3].click()`); // a stop pressed: the fader goes there
    assert.deepEqual([await js(`+document.getElementById("wash-fader").value`), await js(`+document.getElementById("wash-fstrip").getAttribute("aria-valuenow")`), await stops()], [191, 191, ["dry:false", "1:false", "2:false", "3:true", "4:false"]]);
    // the fader on the graph: its head on the bottom edge and its line up through the plot at the fader's place, the stops under their levels' columns
    const geo = await js(`(() => { const s = document.getElementById("wash-fstrip").getBoundingClientRect(), c = document.getElementById("wash-dep"), b = c.getBoundingClientRect(), g = c.getContext("2d");
      const lit = (y) => { const d = g.getImageData(0, y, c.width, 1).data, cols = []; for (let x = 0; x < c.width; x++) if (d[4 * x + 2] > 100) cols.push(x); return cols; }, head = lit(104), line = lit(0);
      return { dots: [...document.querySelectorAll("#wash-stops button")].map((q) => { const r = q.getBoundingClientRect(); return (r.left + r.width / 2 - s.left) / s.width; }), head: (b.left + (head[0] + head[head.length - 1] + 1) / 2 - s.left) / s.width, wide: head.length, line: line.length === 1 && Math.abs(line[0] - (head[0] + 3)) <= 0,
        under: document.getElementById("wash-stops").getBoundingClientRect().top - s.bottom, edge: Math.round(b.bottom - s.bottom), high: Math.round(s.height) }; })()`);
    assert.ok(geo.dots.every((x, k) => Math.abs(x - k / 4) < 0.004) && Math.abs(geo.head - 191 / 255) < 0.006 && geo.wide === 7 && geo.line && geo.under >= 0 && geo.under < 12 && geo.edge === 0 && geo.high === 15, `the fader is the graph's bottom edge, a line up from its head; the stops under it, each at its place: ${JSON.stringify(geo)}`);
    { const r = await js(`(() => { const s = document.getElementById("wash-fstrip"); s.scrollIntoView({ block: "center" }); const b = s.getBoundingClientRect(); return [b.left, b.top + b.height / 2, b.width]; })()`); // the fader under the pointer
      await cdp("Input.dispatchMouseEvent", { type: "mousePressed", x: r[0] + 0.3 * r[2], y: r[1], button: "left", buttons: 1, clickCount: 1 });
      await cdp("Input.dispatchMouseEvent", { type: "mouseMoved", x: r[0] + 0.5 * r[2], y: r[1], button: "left", buttons: 1 });
      await cdp("Input.dispatchMouseEvent", { type: "mouseReleased", x: r[0] + 0.5 * r[2], y: r[1], button: "left", buttons: 0, clickCount: 1 });
      assert.ok(Math.abs(await js(`window.__ww0().fader`) - 128) <= 2 && (await stops())[2] === "2:true", "dragged to the middle: level 2"); }
    await setv("wash-fader", 255);
    for (const w of [900, 901, 700, 420]) {
      await cdp("Emulation.setDeviceMetricsOverride", { width: w, height: 1000, deviceScaleFactor: 1, mobile: false });
      await sleep(300);
      const l = await lay(), sf = await sand();
      assert.ok(sf.fun >= sf.f, `the funnel is drawn at ${w} px (${sf.W} cells: ${sf.fun} lit)`);
      assert.ok(l.above && (l.over <= 0 || w < 540) && l.out === 0 && Math.abs(l.cw - l.cells[0] * (l.ch / l.cells[1])) <= 1, `the wash plate at ${w} px: ${JSON.stringify(l)}`);
    }
    await cdp("Emulation.clearDeviceMetricsOverride");
    await sleep(300);
    let base = 0;
    await setv("wash-fader", 0);
    await sleep(100);
    for (let i = 0; i < 25; i++, await js(`window.__wf(137)`), await sleep(60)) { // (the picture is the settings' and the time's alone: the time stepped on between two looks)
      const s = await sand(), led = s.led.split(/\s+/).map(Number), ok = [0, 0.25, 0.5, 0.75, 1].map((k) => led.map((v) => Math.round(v * k)).join(" ")), dim = led.reduce((a, v) => a + Math.round(v * 0.25), 0);
      assert.ok(s.col.every((c) => ok.includes(c)), `five values: ${s.col}`);
      assert.ok(s.win.slice(1).every(([n, off]) => n >= 5 && n <= 80 && off === 0), `at the minimum a thin stream of grains through the devices' windows: ${JSON.stringify(s.win)}`);
      assert.ok(s.win[0][1] > 30 && s.win[0][2] === dim, `the open page's window at its minimum: its settings as a ghost, at the dimmest value only (${JSON.stringify(s.win[0])}, dim ${dim})`);
      base = s.win[3][0];
    }
    await page("space");
    assert.deepEqual(await js(`[...document.querySelectorAll("#wash-fields label")].map((l) => l.textContent)`), ["amount", "tap: swap · hold: while held", "decay", "tone", "smear", "time", "wet"]);
    await setv("wash-amount", 255);
    let seen = 0;
    for (let i = 0; i < 100 && (await sand()).win[0][1]; i++) await sleep(50); // (the view is drawn a frame after the page changed: the wash's ghost has gone)
    for (let i = 0; i < 30 && !seen; i++, await js(`window.__wf(200)`), await sleep(60)) { const s = await sand(); assert.ok(s.win.slice(0, 3).every(([n, off]) => n <= 80 && off === 0), `space raised: the windows above it as before: ${JSON.stringify(s.win)}`); seen = s.win[3][0] >= 2 * base + 20; }
    assert.ok(seen, "space raised: every grain's copies in its window");
    // a knob turned: seen at once, and its property a step brighter for half a second
    { const lit = async () => (await sand()).win[3][0], k0 = await lit();
      await js(`(() => { const l = [...document.querySelectorAll("#wash-fields label")].find((x) => x.textContent === "time"), x = document.getElementById(l.htmlFor); x.value = 255; x.dispatchEvent(new Event("change")); })()`);
      let hot = (await sand()).win[3];
      for (let i = 0; i < 12 && hot[0] === k0; i++) { await sleep(30); hot = (await sand()).win[3]; } // (drawn a frame later)
      const k1 = hot[0];
      await sleep(700);
      const cold = (await sand()).win[3];
      assert.ok(k1 !== k0, `the time knob turned: the space window differs at once (${k0} -> ${k1} cells)`);
      assert.ok(hot[2] >= cold[2], `and its copies a step brighter while it is in the hand (${hot[2]} -> ${cold[2]})`); }
    await setv("wash-amount", 0);
    await page("wash");
    assert.ok((await js(`[...document.querySelectorAll("#wash-fields label")].map((l) => l.textContent)`)).includes("density"));
    await setv("wash-fader", 255);
    let cloud = 0;
    for (let i = 0; i < 30 && cloud < 300; i++, await js(`window.__wf(200)`), await sleep(60)) cloud = (await sand()).all;
    assert.ok(cloud >= 300, `the wash raised: a cloud of hundreds (${cloud} cells)`);
    // presets and reset: the menu names the preset in use and marks it once a knob moves; the owner's own is saved, comes back as it was, is deleted; reset is the shown level's default, reset all a fresh wash
    await js(`import("/sp-1ll/washpanel.mjs").then((m) => { window.__ww = m.wash; })`);
    const knobv = (t, v) => js(`(() => { const l = [...document.querySelectorAll("#wash-fields label")].find((x) => x.textContent === "${t}"), x = document.getElementById(l.htmlFor); x.value = ${v}; x.dispatchEvent(new Event("change")); })()`);
    const pset = (v) => js(`(() => { const s = document.getElementById("wash-preset"); s.value = ${JSON.stringify(v)}; s.dispatchEvent(new Event("change")); })()`);
    const shown = () => js(`document.getElementById("wash-preset").selectedOptions[0].textContent`);
    const fresh = `import("/sp-1ll/wash.mjs").then((m) => JSON.stringify(m.presetOf(m.washDef(4))))`, now = `import("/sp-1ll/wash.mjs").then((m) => JSON.stringify(m.presetOf(window.__ww())))`;
    await js(`document.getElementById("wash-reset-all").click()`);
    assert.equal(await shown(), "default");
    assert.deepEqual(await js(`[...document.getElementById("wash-preset").options].map((o) => o.value)`), ["default", "deep", "ring + color"]);
    await knobv("pitch", 39);
    assert.equal(await shown(), "default · edited");
    assert.deepEqual(await js(`[window.__ww().deep.pitch, window.__ww().shallow.pitch, ...window.__ww().levels.map((l) => l.pitch)]`), [39, 128, 128, 98, 69, 39], "the knobs are the deep sound's: the levels filled from the shallow one to it");
    await js(`document.getElementById("wash-reset").click()`);
    assert.equal(await js(now), await js(fresh), "reset: the shown sound back at its default");
    await knobv("pitch", 39); await knobv("octaves", 155);
    assert.equal(await js(`document.getElementById("wash-preset-del").disabled`), true);
    await js(`(() => { const x = document.getElementById("wash-preset-name"); x.value = "Mine"; document.getElementById("wash-preset-save").click(); })()`);
    assert.equal(await shown(), "mine");
    // a name that is there already: asked first, replaced at the second press
    const saveAs = (n) => js(`(() => { const x = document.getElementById("wash-preset-name"); x.value = ${JSON.stringify(n)}; document.getElementById("wash-preset-save").click(); })()`);
    await knobv("pitch", 50);
    await saveAs("mine");
    assert.match(await js(`document.getElementById("wash-status").textContent`), /is there already/);
    assert.equal(await shown(), "mine · edited", "not replaced at the first press");
    await saveAs("mine");
    assert.equal(await shown(), "mine");
    // a name that an object has of its own accord is a name like any other; a built-in's is refused
    await saveAs("constructor");
    assert.equal(await shown(), "constructor");
    assert.deepEqual(await js(`[...document.getElementById("wash-preset").options].map((o) => o.value)`), ["default", "deep", "ring + color", "mine", "constructor"]);
    await js(`document.getElementById("wash-preset-del").click()`);
    await saveAs("__proto__");
    assert.equal(await shown(), "__proto__");
    await js(`document.getElementById("wash-preset-del").click()`);
    await saveAs("deep");
    assert.match(await js(`document.getElementById("wash-status").textContent`), /built-in/);
    await pset("mine");
    const mine = await js(now);
    await pset("deep");
    assert.equal(await shown(), "deep");
    assert.ok(await js(`window.__ww().levels[3].scan < 40 && window.__ww().levels[0].pitch === 128`), "the deep preset is in");
    // reset: the shown level back to the preset in use's, not to the default ladder's
    await knobv("scan", 200);
    await js(`document.getElementById("wash-reset").click()`);
    assert.equal(await js(`import("/sp-1ll/wash.mjs").then((m) => JSON.stringify(window.__ww().levels) === JSON.stringify(m.PRESETS.deep().levels))`), true, "reset on a level of deep: deep's level");
    await pset("mine");
    assert.equal(await js(now), mine, "the owner's preset comes back as it was saved");
    await until(`new Promise((res) => { const r = indexedDB.open("sp-1ll"); r.onsuccess = () => { const q = r.result.transaction("settings").objectStore("settings").get("washPresets"); q.onsuccess = () => { r.result.close(); res(!!q.result?.mine); }; }; })`, "kept in the browser", 5000);
    await js(`document.getElementById("wash-preset-del").click()`);
    assert.deepEqual(await js(`[...document.getElementById("wash-preset").options].map((o) => o.value)`), ["", "default", "deep", "ring + color"]);
    assert.equal(await js(now), mine, "deleting a preset leaves the wash as it is");
    await js(`(() => { const x = document.getElementById("wash-g0"); x.value = +x.value ? 0 : 255; x.dispatchEvent(new Event("change")); })()`);
    await js(`document.getElementById("wash-reset-all").click()`);
    assert.equal(await js(`import("/sp-1ll/wash.mjs").then((m) => JSON.stringify({ ...m.washDef(4), group: 2, amt: [0, 255] }) === JSON.stringify(window.__ww()))`), true, "reset all: a fresh wash (the stems' amounts as a fresh one has them)");
    await setv("wash-g1", 0);
    await setv("wash-fader", 255);
    // the audition: the group's stems through the wash's code, live
    assert.equal(await js(`document.getElementById("wash-play").disabled`), false);
    await js(`(() => { const x = document.getElementById("wash-g0"); x.value = +x.value ? 0 : 255; x.dispatchEvent(new Event("change")); })()`);
    await js(`document.getElementById("wash-play").click()`);
    await until(`window.__wp().on && window.__wp().runs > 5`, "the audition's frames flowing", 60000);
    assert.equal(await js(`document.getElementById("wash-play").getAttribute("aria-pressed")`), "true");
    await until(`window.__wp().peak.some((p) => p > 0)`, "it sounds", 5000);
    // the make-up: measured before the first frame; a knob of the sound turned: measured again, the audition playing on
    assert.ok(await js(`window.__wp().gainMs`) >= 0, "the levels measured before the first frame");
    for (const key of ["ArrowDown", "ArrowUp"]) { // (the cut curve's second point a dB down, and back)
      await js(`(() => { window.__wp().gainMs = -1; document.querySelectorAll("#wash-cut-box .cp")[1].dispatchEvent(new KeyboardEvent("keydown", { key: "${key}" })); })()`);
      await until(`window.__wp().gainMs >= 0 && window.__wp().on`, "the levels measured again while it plays", 20000);
    }
    // the transport: the position as bar.beat, moving, on the strip and as the grid plate's marker; a bar on / back, the strip and the
    // grid plate's waveform move it to a bar, the audio thread going on (no new stems, no restart)
    await until(`/^bar \\d+\\.[1-4]$/.test(document.getElementById("wash-pos").textContent) && +document.getElementById("wave").dataset.at > 0`, "the position shown");
    assert.ok(Math.abs(await js(`+document.getElementById("wave").dataset.at - window.__wp().at`)) < 0.02 && Math.abs(await js(`+getComputedStyle(document.getElementById("wash-strip")).getPropertyValue("--at") - window.__wp().at`)) < 0.02);
    const L = 12 * 48000, barF = 4 * 60 / (await js(`+document.getElementById("bpm").value`)) * 48000, runs0 = await js(`window.__wp().runs`);
    const hop = await js(`(() => { const p = window.__wp(), f = document.getElementById("wash-fwd"); f.click(); const a = p.at; f.click(); const b = p.at; document.getElementById("wash-back").click(); return [a, b, p.at]; })()`);
    assert.ok(Math.abs((hop[1] - hop[0]) * L - barF) < 2 && Math.abs(hop[2] - hop[0]) < 1e-9, `a bar on, a bar on, a bar back: ${hop.map((x) => (x * L / barF).toFixed(3))} bars`);
    // (the press, and the place read in the same task; and again once what the audio thread had reported before the press
    // has come in: this task is held 120 ms first, so three or more of its reports are waiting when the press is made;
    // they are from before the move and the head stays where the press put it: it went back to the old place)
    const press = `(() => { const c = document.getElementById("wave"), r = c.getBoundingClientRect(); c.dispatchEvent(new PointerEvent("pointerdown", { clientX: r.left + 0.6 * r.width, clientY: r.top + 5, bubbles: true })); return window.__wp().at; })()`;
    const [at1, late] = await js(`(async () => { for (const t0 = performance.now(); performance.now() - t0 < 120;); const at = ${press}; await new Promise((r) => setTimeout(r, 30)); return [at, window.__wp().at]; })()`);
    assert.ok(late >= at1 && late < at1 + 0.5 * 48000 / L, `reports from before the press don't take the head back: ${late} after ${at1} (it was at ${hop[2]})`);
    assert.ok(Math.abs(at1 - 0.6) < barF / L / 2 + 1e-6 && Math.abs(((at1 - hop[0]) * L / barF) - Math.round((at1 - hop[0]) * L / barF)) < 1e-4, `a press on the grid plate's waveform: to the bar nearest (${at1})`);
    await until(`window.__wp().runs > ${runs0} + 8 && window.__wp().at > ${at1}`, "it plays on from there", 5000);
    assert.ok(await js(`window.__wp().on && !window.__wp().busy`));
    // a press on the waveform while the audition starts (its load gone to the audio thread, the audio not yet up: the
    // press is made inside the audio's resume): the audition goes to the pressed place and the head runs on from it
    // (the page of before: the head stood at the press and the song played from the start, no report taken)
    { await js(`document.getElementById("wash-stop").click()`);
      await js(`(() => { const resume = AudioContext.prototype.resume; window.__pressed = null;
        AudioContext.prototype.resume = function () { AudioContext.prototype.resume = resume; if (window.__wp().busy) window.__pressed = ${press}; return resume.call(this); }; })()`);
      await js(`document.getElementById("wash-play").click()`);
      await until(`window.__wp().on && !window.__wp().busy`, "the audition on again");
      const pressed = await js(`window.__pressed`);
      assert.ok(pressed > 0.5, `the press was made while the audition started (${pressed})`);
      await until(`window.__wp().at > ${pressed}`, "the head runs on from a press made while the audition started", 5000, `[window.__wp().at, window.__wp().runs]`);
      assert.ok(await js(`window.__wp().at`) < pressed + 3 * 48000 / L, "and from there, not from elsewhere"); }
    // the same time, the other controls: a speed step, a mute and "wash only" pressed while the audition starts are what
    // the audio thread plays (what goes to it is read here: its port's messages), and a stop pressed there calls the
    // start off: nothing is loaded, the keys as stopped (the page of before: shown and not sent; the stop lost)
    { await js(`(() => { if (window.__ops) return; const send = MessagePort.prototype.postMessage; window.__ops = [];
        MessagePort.prototype.postMessage = function (m, ...rest) { if (m?.op) window.__ops.push({ op: m.op, r: m.r, mute: m.mute, only: m.par?.[4] }); return send.call(this, m, ...rest); }; })()`);
      // (what the audio thread has: the last value of each kind it was sent)
      const heard = () => js(`(() => { const last = (f) => [...window.__ops].reverse().find(f); return { loads: window.__ops.filter((o) => o.op === "load").length,
        speed: last((o) => o.op === "speed")?.r, mute: last((o) => o.mute !== undefined)?.mute, only: last((o) => o.only !== undefined)?.only }; })()`);
      const startWith = async (inTheStart) => { await js(`document.getElementById("wash-stop").click()`);
        await js(`(() => { const resume = AudioContext.prototype.resume;
          AudioContext.prototype.resume = function () { AudioContext.prototype.resume = resume; if (window.__wp().busy) { ${inTheStart} } return resume.call(this); }; })()`);
        await js(`document.getElementById("wash-play").click()`);
        await until(`!window.__wp().busy`, "the start over"); };
      const tap = (...ids) => ids.map((id) => `document.getElementById("${id}").click();`).join(" ");
      await startWith(""); const plain = await heard();
      assert.deepEqual([plain.speed, plain.mute], [1, 0]);
      await startWith(tap("wash-slower", "wash-m0", "wash-only"));
      const got = await heard(), shown = await js(`[document.getElementById("wash-speed").textContent, window.__wp().mute, window.__wp().only, window.__wp().on]`);
      assert.deepEqual(shown, ["speed x 0.75 · listening only", 1, true, true]);
      assert.deepEqual([got.speed, got.mute, got.only !== plain.only], [0.75, 1, true], `pressed while the audition started: shown ${JSON.stringify(shown)}, the audio thread has ${JSON.stringify(got)} (it had ${JSON.stringify(plain)})`);
      await js(tap("wash-faster", "wash-m0", "wash-only"));
      const back = await heard();
      assert.deepEqual([back.speed, back.mute, back.only], [1, 0, plain.only], "and back");
      await startWith(tap("wash-stop"));
      await sleep(300);
      assert.deepEqual(await js(`[window.__wp().on, window.__wp().busy, document.getElementById("wash-play").getAttribute("aria-pressed"), document.getElementById("wash-play").disabled]`), [false, false, "false", false], "a stop pressed while the audition starts: stopped, the keys as stopped");
      assert.equal((await heard()).loads, back.loads, "and nothing was loaded into the audio");
      assert.equal(await js(`document.getElementById("wash-status").classList.contains("error")`), false);
      await js(`document.getElementById("wash-play").click()`);
      await until(`window.__wp().on && !window.__wp().busy`, "the audition on after a start called off"); }
    // the speed's steps, the device's; listening only
    await js(`document.getElementById("wash-slower").click()`);
    assert.equal(await js(`document.getElementById("wash-speed").textContent`), "speed x 0.75 · listening only");
    { const a = await js(`window.__wp().runs`); await sleep(1600); const b = await js(`window.__wp().runs`), one = 1.6 * (48000 >> await js(`window.__wp().hs`)) / 1920; // (a report: 2 runs of 960 frames)
      assert.ok(b - a > 0.6 * one && b - a < 0.9 * one, `x 0.75: ${b - a} reports in 1.6 s (${one} at x 1)`); }
    for (let k = 0; k < 6; k++) await js(`document.getElementById("wash-faster").click()`);
    assert.deepEqual([await js(`document.getElementById("wash-speed").textContent`), await js(`document.getElementById("wash-faster").disabled`)], ["speed x 2 · listening only", true]);
    for (let k = 0; k < 3; k++) await js(`document.getElementById("wash-slower").click()`);
    assert.equal(await js(`document.getElementById("wash-speed").textContent`), "speed x 1");
    // a mute and "wash only" (listening only): heard at once, no restart, nothing of them in the wash's settings
    const w0 = await js(`JSON.stringify(window.__ww0())`), runs1 = await js(`window.__wp().runs`);
    await setv("wash-fader", 0); // (the dry mix: what a mute takes out is gone at once)
    await js(`document.getElementById("wash-m0").click(); document.getElementById("wash-m1").click()`);
    await until(`window.__wp().peak.every((p) => p === 0)`, "every stem muted: silence", 5000);
    await js(`document.getElementById("wash-m0").click()`);
    await until(`window.__wp().peak.some((p) => p > 0)`, "a stem back: it sounds", 5000);
    await js(`document.getElementById("wash-m1").click(); document.getElementById("wash-only").click()`);
    await until(`window.__wp().peak.every((p) => p === 0)`, "wash only at the bottom: no dry part, so nothing", 5000);
    await setv("wash-fader", 255);
    await until(`window.__wp().peak.some((p) => p > 0)`, "wash only at the top: the bake", 5000);
    // a washed stem muted under "wash only": cut at once as the device cuts its bake (no tail of its wash), and back at once
    await js(`[0, 1, 2, 3].forEach((i) => { const x = document.getElementById("wash-m" + i), g = document.getElementById("wash-g" + i); if (x && g && +g.value > 0 && !x.checked) x.click(); })`);
    await until(`window.__wp().peak.every((p) => p === 0)`, "the washed stems muted under wash only: silence at once (no tail)", 700);
    await js(`[0, 1, 2, 3].forEach((i) => { const x = document.getElementById("wash-m" + i); if (x && x.checked) x.click(); })`);
    await until(`window.__wp().peak.some((p) => p > 0)`, "back: the wash at once", 700);
    await js(`document.getElementById("wash-only").click()`);
    assert.ok(await js(`window.__wp().runs`) > runs1 && await js(`window.__wp().on`));
    assert.equal(await js(`JSON.stringify(window.__ww0())`), w0, "the wash is as it was");
    await page("ring");
    const r0 = await js(`window.__wp().runs`);
    assert.equal(await js(`document.getElementById("wash-scene").getAttribute("aria-pressed")`), "false");
    const pe = (t) => js(`document.getElementById("wash-scene").dispatchEvent(new PointerEvent("${t}", { pointerId: 1, bubbles: true }))`);
    await pe("pointerdown"); await pe("pointerup"); // a tap stays
    assert.equal(await js(`document.getElementById("wash-scene").getAttribute("aria-pressed")`), "true");
    const kb = (t) => js(`document.dispatchEvent(new KeyboardEvent("${t}", { key: "4", bubbles: true }))`); // track 4 = the ring's: held, only while held
    await kb("keydown");
    assert.equal(await js(`document.getElementById("wash-scene").getAttribute("aria-pressed")`), "false");
    await sleep(450); await kb("keyup");
    assert.equal(await js(`document.getElementById("wash-scene").getAttribute("aria-pressed")`), "true");
    await pe("pointerdown"); await pe("pointerup");
    await page("color");
    await until(`window.__wp().runs > ${r0} + 5`, "it plays on across the pages", 5000);
    assert.ok(await js(`window.__wp().on`));
    // while it plays, reset all: the fresh wash's group and amounts go to the audio thread at once (then the wash as it was)
    { const was = await js(`JSON.stringify(window.__ww())`);
      await js(`document.getElementById("wash-reset-all").click()`);
      assert.deepEqual(await js(`[window.__wp().sent, window.__ww().group, window.__wp().on]`), [{ group: 2, amt: [0, 255] }, 2, true], "reset all while it plays: the mix is sent");
      await js(`import("/sp-1ll/washpanel.mjs").then((m) => { const w = window.__ww(); for (const k of Object.keys(w)) delete w[k]; Object.assign(w, ${was}); m.show(); document.getElementById("wash-m0").click(); document.getElementById("wash-m0").click(); })`);
      assert.deepEqual(await js(`[window.__wp().sent.group, JSON.stringify(window.__ww())]`), [JSON.parse(was).group, was]); }
    await js(`document.getElementById("wash-play").click()`); // the play key again: a pause, the position kept
    await until(`!window.__wp().on`, "stopped");
    const r1 = await js(`window.__wp().runs`); await sleep(300);
    assert.equal(await js(`window.__wp().runs`), r1);
    assert.ok(await js(`window.__wp().at`) > 0 && await js(`document.getElementById("wash-play").getAttribute("aria-pressed")`) === "false");
    await js(`document.getElementById("wash-stop").click()`); // stop: back to the start
    await until(`window.__wp().at === 0 && /^(bar 1\\.1|0:00\\.0)$/.test(document.getElementById("wash-pos").textContent) && +document.getElementById("wave").dataset.at === 0`, "stop is the start (before the first bar: the time)");
    // the ends: no bar back at the start, none on in the last bar
    assert.deepEqual(await js(`["wash-back", "wash-fwd"].map((id) => document.getElementById(id).disabled)`), [true, false]);
    assert.deepEqual(await js(`import("/sp-1ll/washpanel.mjs").then((m) => { m.seek(1); return ["wash-back", "wash-fwd"].map((id) => document.getElementById(id).disabled); })`), [false, true]);
    await js(`document.getElementById("wash-stop").click()`);
    // baked into the upload: header byte 499 = the count
    await js(`document.getElementById("wash-on").click()`);
    // bake on takes the set's pad mode to granular (the layer a baked wash is played from) and says so; the set plate changes it back
    { const pads = `document.getElementById([...document.querySelectorAll("#set-settings label")].find((x) => x.textContent === "function + track").htmlFor)`;
      assert.equal(await js(`${pads}.value`), "granular", "bake on: the set's pad mode");
      assert.match(await js(`document.getElementById("wash-status").textContent`), /^bake on: the set's function \+ track is now granular/);
      await js(`(() => { const s = ${pads}; s.value = ""; s.dispatchEvent(new Event("change", { bubbles: true })); })()`);
      assert.equal(await js(`${pads}.value`), "", "and back by hand");
      // the line holds only while it is so: gone once the set is changed back, and once bake is off
      const status = () => js(`document.getElementById("wash-status").textContent`), bake = (t) => js(`[...document.querySelectorAll("#wash-bake button")].find((b) => b.textContent === "${t}").click()`);
      const UNREACHED = /^bake on, but this set's function \+ track is on the device's default, chords: the device plays a baked wash only in a granular set\. the set plate changes it; then upload the set\.$/;
      assert.match(await status(), UNREACHED, "the set changed back: the line is gone, and the plate says the device would not play the wash");
      await bake("off"); await bake("on");
      assert.equal(await js(`${pads}.value`), "granular"); assert.match(await status(), /^bake on: the set's function \+ track is now granular/);
      await bake("off");
      assert.doesNotMatch(await status(), /^bake on/, "bake off: the line is gone");
      // no stem in the wash: nothing is baked, so bake on leaves the set alone and says nothing of it
      await js(`(() => { const s = ${pads}; s.value = ""; s.dispatchEvent(new Event("change", { bubbles: true })); })()`);
      const amounts = await js(`[0, 1, 2, 3].map((i) => document.getElementById("wash-g" + i)?.value)`);
      const amount = (i, v) => js(`(() => { const x = document.getElementById("wash-g${i}"); if (x) { x.value = ${JSON.stringify(v)}; x.dispatchEvent(new Event("change")); } })()`);
      for (let i = 0; i < 4; i++) await amount(i, "0");
      await bake("on");
      assert.equal(await js(`${pads}.value`), "", "bake on with no stem in the wash: the set stays");
      assert.doesNotMatch(await status(), /^bake on/, "and nothing is said of the set");
      await bake("off");
      for (let i = 0; i < 4; i++) if (amounts[i] != null) await amount(i, amounts[i]);
      await bake("on");
      await js(`(() => { const s = ${pads}; s.value = ""; s.dispatchEvent(new Event("change", { bubbles: true })); })()`);
      assert.match(await status(), UNREACHED, "bake on, stems in the wash, the set on chords: said"); }
    assert.match(await js(`document.getElementById("wash-info").textContent`), /^4 levels x 1 stem · bakes [\d.]+ mib · song [\d.]+ mib · (set|an empty card) [\d.]+ of [\d.]+ mib · \d+ min left at this rate$/);
    assert.ok(!(await js(`document.getElementById("wash-info").classList.contains("error")`)), "the set fits");
    // the size line follows a lo-fi change at once (the bakes at 24 kHz when every stem is lo-fi), and says when the card's song region is too small
    { const mibs = async () => (await js(`document.getElementById("wash-info").textContent`)).match(/bakes ([\d.]+) mib · song ([\d.]+) mib/).slice(1).map(Number);
      // (and the cut graph's line: drawn again at the song's new rate, up to what that holds: 12 kHz of the graph's 20 at 24 kHz)
      const lineEnd = () => js(`(() => { const c = document.getElementById("wash-cut"), span = c.width - 11, d = c.getContext("2d").getImageData(0, 0, c.width, 96).data; let end = 0;
        for (let x = 5; x <= 5 + span; x++) for (let y = 0; y < 96; y++) if (d[4 * (y * c.width + x) + 2] > 250) end = x;
        return (end - 5) / span; })()`);
      const endAt = (lo) => (lo === "0" ? 1 : Math.log(12000 / 20) / Math.log(1000)), flip = (lo) => (lo === "0" ? "1" : "0");
      const lo0 = await js(`document.getElementById("lofi").value`), a = await mibs(), end0 = await lineEnd();
      assert.ok(Math.abs(end0 - endAt(lo0)) < 0.01, `the cut line ends at ${end0.toFixed(3)} of the graph (lo-fi ${lo0})`);
      await js(`(() => { const x = document.getElementById("lofi"); x.value = ${JSON.stringify("__LO__")} === "0" ? "1" : "0"; x.dispatchEvent(new Event("change")); })()`.replace("__LO__", lo0));
      const b = await mibs(), end1 = await lineEnd();
      assert.ok(Math.abs(end1 - endAt(flip(lo0))) < 0.01, `lo-fi changed: the cut line drawn again at once, to ${end1.toFixed(3)} of the graph (was ${end0.toFixed(3)})`);
      assert.ok(lo0 === "0" ? b[0] < 0.6 * a[0] && b[1] < 0.6 * a[1] : b[0] > 1.6 * a[0] && b[1] > 1.6 * a[1], `a lo-fi change: the size line at once (bakes, song ${a} -> ${b} mib)`);
      await js(`(() => { const x = document.getElementById("lofi"); x.value = ${JSON.stringify(lo0)}; x.dispatchEvent(new Event("change")); })()`);
      assert.deepEqual(await mibs(), a, "and back");
      assert.equal(await lineEnd(), end0, "and the cut line back");
      await js(`import("/sp-1ll/washpanel.mjs").then((m) => { const z = m.state().size; m.state().was = { ...z }; z.used = z.total - 1048576; z.known = true; const x = document.getElementById("wash-g0"); x.dispatchEvent(new Event("input")); x.dispatchEvent(new Event("change")); })`);
      assert.match(await js(`document.getElementById("wash-info").textContent`), /· set [\d.]+ of [\d.]+ mib · more than the card's song region holds/);
      assert.ok(await js(`document.getElementById("wash-info").classList.contains("error")`), "a set that does not fit: the size line warns");
      await js(`import("/sp-1ll/washpanel.mjs").then((m) => { Object.assign(m.state().size, m.state().was); delete m.state().was; m.sized(); })`);
      assert.ok(!(await js(`document.getElementById("wash-info").classList.contains("error")`)), "and fits again"); }
    await until(`!document.getElementById("upload").disabled`, "upload ready");
    const n0 = await js(`window.__packed.length`), lineMib = +(await js(`document.getElementById("wash-info").textContent`)).match(/song ([\d.]+) mib/)[1];
    await js(`document.getElementById("upload").click()`);
    await until(`window.__packed.length > ${n0} && /^uploaded/.test(document.getElementById("up-status").textContent)`, "uploaded with its wash", 90000, UP_STATUS);
    assert.equal(G.parseSongHeader(Uint8Array.from(await js(`[...window.__packed[${n0}]]`))).bakes, 4);
    // the upload does not send the set: with no set on the card the device would not reach the wash, and the upload
    // and the card's line say so and what to do; the set uploaded as granular: neither says it
    { const FIX = "to reach it, set function \\+ track to granular on the set plate and upload the set\\.$";
      const lines = () => js(`["up-status", "lib-status"].map((id) => document.getElementById(id).textContent)`);
      const pick = (v) => js(`(() => { const s = document.getElementById([...document.querySelectorAll("#set-settings label")].find((x) => x.textContent === "function + track").htmlFor); s.value = ${JSON.stringify(v)}; s.dispatchEvent(new Event("change", { bubbles: true })); })()`);
      const sendSet = async (what) => { await until(`!document.getElementById("set-upload").disabled`, `set upload ready (${what})`);
        await js(`document.getElementById("set-upload").click()`);
        await until(`/^set uploaded/.test(document.getElementById("set-status").textContent) && !document.getElementById("set-upload").disabled`, `the set uploaded (${what})`, 60000, `document.getElementById("set-status").textContent`); };
      await until(`/baked wash/.test(document.getElementById("lib-status").textContent)`, "the card read again after the upload: its line says it");
      const [up, lib] = await lines();
      assert.match(up, new RegExp(`^uploaded ".*" \\([\\d.]+ mib\\)\\. this song has a baked wash, but there is no set on the card \\(the device then plays chords on function \\+ track\\): the device will not play the wash\\. ${FIX}`));
      assert.match(lib, new RegExp(`^\\d+ songs on the card\\. (a song on the card has|\\d+ songs on the card have) a baked wash, but there is no set on the card .*${FIX}`));
      await pick("hot cues"); await sendSet("hot cues");
      assert.match((await lines())[1], /a baked wash, but the set on the card has function \+ track on hot cues: the device will not play the wash\./);
      assert.match((await lines())[0], /^uploaded ".*" \([\d.]+ mib\)\. this song has a baked wash, but the set on the card has function \+ track on hot cues: /, "the upload's line says it with the card's reason of now (it kept the reason of the upload: no set)");
      await pick("granular"); await sendSet("granular");
      assert.doesNotMatch((await lines())[1], /baked wash/, "a granular set on the card: nothing to say");
      assert.match((await lines())[0], /^uploaded ".*" \([\d.]+ mib\)\.$/, "and the upload's line no longer asks for what was just done");
      // the set changed away again: the note is back on the upload's line (it stayed clean beside a card line that warned)
      await pick("loop rolls"); await sendSet("loop rolls");
      assert.match((await lines())[0], /^uploaded ".*" \([\d.]+ mib\)\. this song has a baked wash, but the set on the card has function \+ track on loop rolls: /);
      assert.match((await lines())[1], /a baked wash, but the set on the card has function \+ track on loop rolls: /, "the card's line: the same reason");
      await pick("granular"); await sendSet("granular");
      assert.match((await lines())[0], /^uploaded ".*" \([\d.]+ mib\)\.$/);
      await pick(""); }
    // a control moved while the wash bakes is the next upload's: this one is the song as it was at the press (a stem's
    // amount turned the moment the bake begins: the header's group is the pressed one, and the upload is whole)
    { const pressed = G.parseSongHeader(Uint8Array.from(await js(`[...window.__packed[${n0}]]`))), n1 = await js(`window.__packed.length`);
      await until(`!document.getElementById("upload").disabled`, "upload ready again");
      await js(`(() => {
        const status = document.getElementById("up-status"), knob = document.getElementById("wash-g0");
        const turn = new MutationObserver(() => {
          if (!/^baking the wash/.test(status.textContent)) return;
          turn.disconnect();
          window.__g0 = +knob.value; knob.value = window.__g0 ? 0 : 255; knob.dispatchEvent(new Event("change"));
        });
        turn.observe(status, { childList: true, characterData: true, subtree: true });
        document.getElementById("upload").click();
      })()`);
      await until(`/^(uploaded|upload stopped)/.test(document.getElementById("up-status").textContent) && !document.getElementById("upload").disabled`, "the upload over", 90000);
      assert.match(await js(`document.getElementById("up-status").textContent`), /^uploaded/);
      assert.notEqual(await js(`+document.getElementById("wash-g0").value`), await js(`window.__g0`), "the knob was turned while it baked");
      const got = G.parseSongHeader(Uint8Array.from(await js(`[...window.__packed[${n1}]]`)));
      assert.deepEqual([got.bakes, got.bake_group], [pressed.bakes, pressed.bake_group], "the song as pressed: its levels and its washed stems");
      await js(`(() => { const knob = document.getElementById("wash-g0"); knob.value = window.__g0; knob.dispatchEvent(new Event("change")); })()`); }
    { const mib = +(await js(`document.getElementById("up-status").textContent`)).match(/\(([\d.]+) mib\)/i)[1];
      assert.ok(Math.abs(mib - lineMib) <= 0.1 + 0.01 * mib, `the size line's song (${lineMib} mib) is the upload's (${mib.toFixed(2)} mib)`); }
    await js(`document.getElementById("wash-on").click()`);
    await js(`(() => { const x = document.getElementById("wash-g0"); x.value = +x.value ? 0 : 255; x.dispatchEvent(new Event("change")); })()`);
    assert.equal(await js(`document.getElementById("wash-info").textContent`), "not baked");

    // real pointer events on a knob: drag, let go, press the same knob and drag again; a scene key while it is held
    await js(`(() => { const x = document.getElementById("wash-g0"); x.value = +x.value ? 0 : 255; x.dispatchEvent(new Event("change")); })()`);
    await js(`document.getElementById("wash-play").click()`);
    await until(`window.__wp().on && window.__wp().runs > 5`, "the audition again", 60000);
    await page("ring");
    await js(`document.querySelector("#wash-fields .knob").scrollIntoView({ block: "center" })`);
    const kn = async () => js(`(() => { const r = document.querySelectorAll("#wash-fields .knob")[1].getBoundingClientRect(); return [r.left + r.width / 2, r.top + 16]; })()`);
    const kv = () => js(`+document.querySelectorAll("#wash-fields .knob")[1].getAttribute("aria-valuenow")`);
    const mouse = (type, x, y, buttons) => cdp("Input.dispatchMouseEvent", { type, x, y, button: "left", buttons, clickCount: 1 });
    const pull = async (dy, mid) => {
      const [x, y] = await kn();
      await mouse("mousePressed", x, y, 1);
      for (let k = 1; k <= 8; k++) { await mouse("mouseMoved", x + k, y - dy * k / 8, 1); if (k === 4) await mid?.(); }
      await mouse("mouseReleased", x + 8, y - dy, 0);
    };
    await setv("wash-amount", 255);
    const v0 = await kv();
    await pull(40);
    const v1 = await kv();
    assert.ok(v1 > v0 + 40, `the first drag: ${v0} -> ${v1}`);
    assert.equal(await js(`String(getSelection())`), "", "a drag selects no text");
    await pull(-60);
    const v2 = await kv();
    assert.ok(v2 < v1 - 60, `the second drag on the same knob: ${v1} -> ${v2}`);
    assert.ok(await js(`window.__wp().on`), "the audition plays on");
    await pull(30, async () => { await kb("keydown"); await kb("keyup"); }); // the ring's scene key in the middle of a drag
    assert.equal(await js(`document.getElementById("wash-scene").getAttribute("aria-pressed")`), "true", "the plate is drawn at the release");
    const s2 = await kv(), d2 = await js(`window.__wd().ring.sound.pitch`);
    assert.equal(s2, d2, "the knob shows the device's sound");
    assert.ok(s2 > v2 + 30 && s2 < v2 + 90, `a scene key in a drag: the drag turns on, the device has one sound in both scenes (${v2} -> ${s2})`);
    await pe("pointerdown"); await pe("pointerup"); // back in the scene the drag began in
    const v3 = await kv();
    assert.equal(v3, s2, "and the first scene shows the same sound");
    { // the other buttons turn nothing
      const [x, y] = await kn();
      for (const [button, buttons] of [["right", 2], ["middle", 4]]) {
        await cdp("Input.dispatchMouseEvent", { type: "mousePressed", x, y, button, buttons, clickCount: 1 });
        await cdp("Input.dispatchMouseEvent", { type: "mouseMoved", x, y: y - 40, button, buttons });
        await cdp("Input.dispatchMouseEvent", { type: "mouseReleased", x, y: y - 40, button, buttons: 0, clickCount: 1 });
      }
      assert.equal(await kv(), v3, "the right and the middle button turn no knob");
      // a knob held: another pointer on a page key does nothing
      await mouse("mousePressed", x, y, 1); await mouse("mouseMoved", x, y - 10, 1);
      await js(`(() => { const b = [...document.querySelectorAll("#wash-pages button")].find((b) => b.textContent === "color"); for (const t of ["pointerdown", "pointerup"]) b.dispatchEvent(new PointerEvent(t, { pointerId: 7, bubbles: true, cancelable: true })); b.click(); })()`);
      await mouse("mouseMoved", x, y - 30, 1);
      const v4 = await kv();
      await mouse("mouseReleased", x, y - 30, 0);
      assert.ok(v4 > v3 + 30 && await js(`[...document.querySelectorAll("#wash-pages button")].find((b) => b.getAttribute("aria-pressed") === "true").textContent`) === "ring", `another pointer in a drag: the page stays, the knob goes on (${v3} -> ${v4})`);
    }
    // a drop that carries no file changes nothing; something else stopping the audition is said
    await js(`document.body.dispatchEvent(new DragEvent("drop", { bubbles: true, cancelable: true, dataTransfer: new DataTransfer() }))`);
    await sleep(200);
    assert.ok(await js(`window.__wp().on`), "an empty drop is not a load");
    await js(`document.getElementById("play").click()`);
    await until(`!window.__wp().on`, "stopped by the engine preview", 60000);
    await until(`/^the audition stopped: the engine preview plays/.test(document.getElementById("wash-status").textContent)`, "it says why");
    await js(`document.getElementById("stop").click()`);
    await js(`(() => { const x = document.getElementById("wash-g0"); x.value = +x.value ? 0 : 255; x.dispatchEvent(new Event("change")); })()`);
    // full quality (lo-fi off, 16 bits): the bakes and the upload
    const pick = (id, t) => js(`[...document.querySelectorAll("#${id} + .hw-sel button")].find((b) => b.textContent === "${t}").click()`);
    await js(`(() => { const x = document.getElementById("wash-g0"); x.value = +x.value ? 0 : 255; x.dispatchEvent(new Event("change")); })()`);
    await pick("lofi", "off"); await pick("bits", "16");
    await js(`document.getElementById("wash-on").click()`);
    await until(`!document.getElementById("upload").disabled`, "upload ready");
    const n1 = await js(`window.__packed.length`);
    await js(`document.getElementById("upload").click()`);
    await until(`window.__packed.length > ${n1} && /^uploaded/.test(document.getElementById("up-status").textContent) || document.getElementById("up-status").classList.contains("error")`, "uploaded at full quality with its wash", 120000, UP_STATUS);
    assert.match(await js(`document.getElementById("up-status").textContent`), /^uploaded/);
    assert.equal(G.parseSongHeader(Uint8Array.from(await js(`[...window.__packed[${n1}]]`))).bakes, 4);
    await pick("lofi", "24k"); await pick("bits", "12");
    await js(`document.getElementById("wash-on").click()`);
    await js(`(() => { const x = document.getElementById("wash-g0"); x.value = +x.value ? 0 : 255; x.dispatchEvent(new Event("change")); })()`);
  }, washAsNew);

  await check("the wash's movers: a page of the wash plate sets the set's three (shape, what it moves, amount, period), each with what it costs; they pack into set bytes 501-506; reset clears them", async () => {
    const press = (t) => js(`[...document.querySelectorAll("#wash-pages button")].find((b) => b.textContent === ${JSON.stringify(t)}).click()`);
    const setv = (id, v) => js(`(() => { const x = document.getElementById("${id}"); x.value = ${JSON.stringify(String(v))}; x.dispatchEvent(new Event("change", { bubbles: true })); })()`);
    const note = (i) => js(`document.getElementById("wash-mv${i}-note").textContent`);
    const bytes = `(async () => { const d = await new Promise((res, rej) => { const r = indexedDB.open("sp-1ll"); r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error); });
      const set = await new Promise((res, rej) => { const r = d.transaction("settings").objectStore("settings").get("set"); r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error); });
      d.close();
      return [...(await import(new URL("set.mjs", location.href).href)).setRecord({ settings: set.settings }).subarray(501, 507)].join(","); })()`;
    assert.deepEqual(await js(`[...document.querySelectorAll("#wash-pages button")].map((b) => b.textContent)`), ["wash", "ring", "color", "space", "movers"]);
    await press("movers");
    assert.match(await js(`document.getElementById("wash-sound").textContent`), /^4 · the movers: up to three slow movements of the wash/);
    assert.deepEqual(await js(`[0, 1, 2].map((i) => document.getElementById("wash-mv" + i + "-note").textContent)`), ["off.", "off.", "off."]);
    await setv("wash-mv0-shape", "sine");
    assert.match(await note(0), /^once every 4\.\d s\. costs nothing with the wash down; with it up, 5 cycles a frame\.$/, "a mover on: the level, amount 16, its period and cost");
    await setv("wash-mv0-target", "filter"); await setv("wash-mv0-amount", 31); await setv("wash-mv0-period", 31);
    assert.match(await note(0), /^once every 60 s\. costs nothing with the wash down; with it up, (5 cycles a frame and a dj filter on each washed stem \((28|55) cycles each\)|\d+ cycles a frame \(5, and a dj filter on \d washed stems?: (28|55) each\))\. no room: that stem's filter is not moved\.$/);
    await setv("wash-mv2-shape", "random"); await setv("wash-mv2-target", "space"); await setv("wash-mv2-period", 0);
    assert.deepEqual(await js(`[0, 1, 2].map((i) => document.querySelector("#wash-mv" + i + "-period + .knob em").textContent)`), ["60 s", "4.6 s", "0.3 s"], "a period knob reads its seconds");
    // a mover a row, its controls in the same columns whatever they are set to (two are on here, one off)
    { const cols = await js(`[0, 1, 2].map((i) => ["shape", "target", "amount", "period"].map((k) => Math.round(document.getElementById("wash-mv" + i + "-" + k).nextElementSibling.getBoundingClientRect().left)).join())`);
      const tops = await js(`[0, 1, 2].map((i) => Math.round(document.getElementById("wash-mv" + i + "-amount").nextElementSibling.getBoundingClientRect().top))`);
      assert.ok(cols[0] === cols[1] && cols[1] === cols[2] && tops[0] < tops[1] && tops[1] < tops[2], `the movers' columns ${JSON.stringify(cols)}, rows ${tops}`); }
    assert.equal(await note(2), "once every 0.3 s. 2 cycles a frame on the space; it moves the space down from where its fader has it and back, never above.");
    // sine 1 | 31 << 3, filter 3 | 31 << 3; the second off (shape 0; its amount and period kept); random 4 | 16 << 3, space 4 | 0
    await until(`${bytes}.then((x) => x === "249,251,128,129,132,4")`, "the movers in the set's record", 5000, bytes);
    assert.deepEqual(await js(`[...document.querySelectorAll("#wash-fields select")].filter((x) => getComputedStyle(x).display !== "none" && x.offsetWidth > 2).length`), 0, "no native select shows");
    await js(`document.getElementById("wash-reset").click()`);
    assert.deepEqual(await js(`[0, 1, 2].map((i) => document.getElementById("wash-mv" + i + "-note").textContent)`), ["off.", "off.", "off."]);
    await until(`${bytes}.then((x) => x === "0,0,0,0,0,0")`, "reset: none", 5000, bytes);
    await press("wash");
  });
  await check("baked speeds: six keys on the song plate, tape-style or pitch kept and the method, the size they add; the upload carries them; no room on the card for them is said and not uploaded; the wash audition at a step baked pitch kept plays the stretched stems at x 1", async () => {
    const key = (k) => js(`document.getElementById("spd-k${k}").click()`), note = () => js(`document.getElementById("spd-note").textContent`);
    const pick = (id, v) => js(`(() => { const s = document.getElementById("${id}"); s.value = ${JSON.stringify(v)}; s.dispatchEvent(new Event("change", { bubbles: true })); })()`);
    assert.deepEqual(await js(`[...document.querySelectorAll("#spd-keys button")].map((b) => b.textContent + " " + b.getAttribute("aria-pressed"))`),
      ["x 0.5 false", "x 0.67 false", "x 0.75 false", "x 1.33 false", "x 1.5 false", "x 2 false"]);
    assert.match(await note(), /^no speed baked: every step is played live on the device/);
    assert.equal(await js(`document.getElementById("spd-method-row").hidden`), true);
    await key(-1); await key(3);
    assert.deepEqual(await js(`[...document.querySelectorAll("#spd-keys button")].filter((b) => b.getAttribute("aria-pressed") === "true").map((b) => b.textContent)`), ["x 0.75", "x 2"]);
    assert.match(await note(), /^tape-style · x 0\.75 [\d.]+ mib · x 2 [\d.]+ mib · [\d.]+ mib in all, \d+ tracks$/, "the size the two steps add, a step each and in all");
    { const [a, b, all] = (await note()).match(/x 0\.75 ([\d.]+) mib · x 2 ([\d.]+) mib · ([\d.]+) mib/).slice(1).map(Number);
      assert.ok(a / b > 2 && a / b < 3.5 && Math.abs(a + b - all) < 0.15, `x 0.75 is about 8/3 of x 2 (a line of tenths of a mib), and the two are the total (${a}, ${b}, ${all})`); }
    await pick("spd-pitch", "kept");
    assert.equal(await js(`document.getElementById("spd-method-row").hidden`), false, "pitch kept: the method shows");
    assert.match(await note(), /^pitch kept · x 0\.75 /);
    assert.equal(await js(`[...document.querySelectorAll("#spd-keys ~ * select")].filter((x) => getComputedStyle(x).display !== "none" && x.offsetWidth > 2).length`), 0, "no native select shows");
    // the upload carries them: the header's byte 199 (x 0.75, x 2, pitch kept)
    assert.equal(await js(`document.getElementById("spd-note").classList.contains("error")`), false);
    await until(`!document.getElementById("upload").disabled`, "upload ready");
    const n0 = await js(`window.__packed.length`);
    await js(`document.getElementById("upload").click()`);
    await until(`window.__packed.length > ${n0} && /^uploaded /.test(document.getElementById("up-status").textContent)`, "uploaded with two speeds, pitch kept", 120000, UP_STATUS);
    assert.equal(await js(`window.__packed[${n0}][199]`), 0x80 | 1 << 2 | 1 << 5);
    // no room on the card for them: said under the keys and by the upload, which sends nothing, before any work. The room is the
    // catalog's own count: with a place one block short it is refused, with the exact place it goes up and the image is that long.
    // (The card's end as the wash plate's size has it, changed for one task: the line drawn and upload pressed in it, before a card read puts it back.)
    // ("uploaded" is said before the card is read again; till that read ends the upload button is off and a press is not taken.)
    await until(`!document.getElementById("upload").disabled`, "the card read again after the upload", 120000, UP_STATUS);
    const n1 = await js(`window.__packed.length`);
    // the song's blocks as the page counts them: the shortest empty card it is not refused on
    const ROOM = `const z = m.state().size, was = { ...z }, s = document.getElementById("spd-method"), note = document.getElementById("spd-note");
      const at = (n) => { z.entries = []; z.end = G.DATA + n; z.known = true; s.dispatchEvent(new Event("change", { bubbles: true })); return note.classList.contains("error"); };
      const back = () => { Object.assign(z, was); s.dispatchEvent(new Event("change", { bubbles: true })); };`;
    const blocks = await js(`Promise.all([import("/sp-1ll/washpanel.mjs"), import("/sp-1ll/song.mjs")]).then(([m, G]) => { ${ROOM}
      let lo = 0, hi = 1 << 22; while (hi - lo > 1) { const mid = (lo + hi) >> 1; if (at(mid)) lo = mid; else hi = mid; }
      const seen = [hi, at(hi - 1), at(hi), at(hi + 1)]; back(); return seen; })`);
    assert.deepEqual(blocks.slice(1), [true, false, false], "a block under: refused; exact, a block over: not");
    const full = await js(`Promise.all([import("/sp-1ll/washpanel.mjs"), import("/sp-1ll/song.mjs")]).then(([m, G]) => { ${ROOM}
      at(${blocks[0]} - 1); const seen = [note.textContent, note.classList.contains("error")];
      document.getElementById("upload").click(); seen.push(document.getElementById("up-status").textContent);
      back(); seen.push(note.classList.contains("error")); return seen; })`);
    assert.match(full[0], /^pitch kept · x 0\.75 [\d.]+ mib · x 2 [\d.]+ mib · [\d.]+ mib in all, \d+ tracks\. the baked speeds are [\d.]+ mib: the song with them is [\d.]+ mib, and the card's song region has no place that long\. bake fewer speeds, or make room on the card\.$/);
    assert.deepEqual(full.slice(1), [true, full[2], false]);
    assert.match(full[2], /^not uploaded: the baked speeds are [\d.]+ mib: /);
    await sleep(500);
    assert.equal(await js(`window.__packed.length`), n1, "a block under: nothing packed, nothing sent");
    await js(`Promise.all([import("/sp-1ll/washpanel.mjs"), import("/sp-1ll/song.mjs")]).then(([m, G]) => { ${ROOM} at(${blocks[0]}); document.getElementById("upload").click(); back(); })`);
    await until(`window.__packed.length > ${n1} && /^(uploaded |upload stopped|not uploaded)/.test(document.getElementById("up-status").textContent)`, "the exact fit: packed", 120000, UP_STATUS);
    assert.equal(await js(`window.__packedLen / 512`), blocks[0], "the exact fit: the image is as long as the page counted (the header, the stems, the note track, the speeds' tracks and their table)");
    await until(`/^uploaded /.test(document.getElementById("up-status").textContent)`, "the exact fit: uploaded", 120000, UP_STATUS);
    // the audition: a step baked pitch kept is played from the stretched stems at x 1; a step not baked, and x 1, by the stems as they are
    await js(`(() => { if (window.__loads) return; const send = MessagePort.prototype.postMessage; window.__loads = [];
      MessagePort.prototype.postMessage = function (m, ...rest) { if (m?.op === "load" && m.stems) window.__loads.push({ frames: m.stems[0].length }); if (m?.op === "speed") window.__loads.push({ r: m.r }); return send.call(this, m, ...rest); }; })()`);
    const last = () => js(`(() => { const l = window.__loads, at = l.map((x) => x.frames !== undefined).lastIndexOf(true); return { frames: l[at]?.frames, r: [...l].reverse().find((x) => x.r !== undefined)?.r, loads: l.filter((x) => x.frames !== undefined).length }; })()`);
    const on = (what) => until(`window.__wp().on && !window.__wp().busy`, what, 60000, `document.getElementById("wash-status").textContent`);
    await js(`document.getElementById("wash-stop").click()`); await js(`document.getElementById("wash-play").click()`); await on("the audition at x 1");
    const plain = await last();
    assert.equal(plain.r, 1);
    await js(`document.getElementById("wash-slower").click()`);
    assert.equal(await js(`document.getElementById("wash-speed").textContent`), "speed x 0.75 · baked, pitch kept: as the device plays it");
    await until(`window.__loads.filter((x) => x.frames !== undefined).length > ${plain.loads}`, "the audition loaded again for the step", 60000, `document.getElementById("wash-status").textContent`); await on("the audition at the baked step");
    let kept = await last();
    assert.ok(Math.abs(kept.frames / plain.frames - 4 / 3) < 0.001 && kept.r === 1, `a step baked pitch kept: the stems 4/3 as long, played at x 1 (${JSON.stringify(kept)}, x 1: ${JSON.stringify(plain)})`);
    // pressed while such a start is still making its stems (in the task of the play press): a speed step away, the plan to
    // tape-style: what plays is what the plate then shows, not the stretched stems the start was for
    const idle = () => until(`!window.__wp().busy && !window.__wp().on`, "stopped", 60000);
    const loads = () => js(`window.__loads.filter((x) => x.frames !== undefined).length`);
    const shown = async (what, frames, r, n0) => { await until(`window.__loads.filter((x) => x.frames !== undefined).length > ${n0} && !window.__wp().busy && window.__wp().on`, what, 60000, `document.getElementById("wash-status").textContent`);
      const l = await last(); assert.ok(l.frames === frames && Math.abs(l.r - r) < 1e-9, `${what}: ${JSON.stringify(l)}, wanted ${frames} frames at ${r}`); };
    await js(`document.getElementById("wash-stop").click()`); await idle();
    let m0 = await loads();
    await js(`document.getElementById("wash-play").click(); document.getElementById("wash-slower").click()`);
    await shown("a step to x 0.67 pressed in the start for x 0.75 pitch kept", plain.frames, 2 / 3, m0);
    await js(`document.getElementById("wash-stop").click()`); await idle(); await js(`document.getElementById("wash-faster").click()`);
    m0 = await loads();
    await js(`document.getElementById("wash-play").click(); const s = document.getElementById("spd-pitch"); s.value = "tape"; s.dispatchEvent(new Event("change", { bubbles: true }))`);
    await shown("tape-style picked in the start for x 0.75 pitch kept", plain.frames, 0.75, m0);
    m0 = await loads();
    await pick("spd-pitch", "kept"); await shown("pitch kept again", kept.frames, 1, m0);
    // a start that is to begin again says so; stop pressed then: it does not begin, the line no longer says it, and the next play plays
    await js(`document.getElementById("wash-stop").click()`); await idle();
    m0 = await loads();
    const pend = await js(`(async () => { document.getElementById("wash-play").click(); document.getElementById("wash-slower").click();
      for (let k = 0; k < 8; k++) await Promise.resolve(); // (the step's own stop, then its play: a few turns of the same task)
      const a = document.getElementById("wash-status").textContent;
      document.getElementById("wash-stop").click(); return [a, document.getElementById("wash-status").textContent, document.getElementById("wash-play").getAttribute("aria-pressed")]; })()`);
    assert.equal(pend[0], "starting again as soon as the stems on their way are made…");
    assert.ok(!/^starting again/.test(pend[1]) && pend[2] === "false", `stop on a start that was to begin again: ${JSON.stringify(pend)}`);
    await idle(); await sleep(500);
    assert.deepEqual(await js(`[window.__wp().on, window.__wp().busy]`), [false, false], "it stays stopped");
    assert.equal(await loads(), m0, "nothing was loaded");
    await js(`document.getElementById("wash-faster").click(); document.getElementById("wash-play").click()`);
    await shown("the next play, at x 0.75 pitch kept", kept.frames, 1, m0);
    kept = await last();
    await js(`document.getElementById("wash-slower").click()`);
    assert.equal(await js(`document.getElementById("wash-speed").textContent`), "speed x 0.67 · listening only");
    await until(`window.__loads.filter((x) => x.frames !== undefined).length > ${kept.loads}`, "loaded again for a step not baked", 60000); await on("the audition at a step not baked");
    const live = await last();
    assert.ok(live.frames === plain.frames && Math.abs(live.r - 2 / 3) < 1e-9, `a step not baked: the stems as they are, resampled (${JSON.stringify(live)})`);
    // tape-style: the baked step is what the resampling plays, no other stems
    await js(`document.getElementById("wash-faster").click()`); await until(`window.__loads.filter((x) => x.frames !== undefined).length > ${live.loads}`, "the baked step again", 60000); await on("on");
    const again = await last();
    await pick("spd-pitch", "tape");
    assert.equal(await js(`document.getElementById("wash-speed").textContent`), "speed x 0.75 · baked, tape-style: as the device plays it");
    await until(`window.__loads.filter((x) => x.frames !== undefined).length > ${again.loads}`, "tape-style: loaded again", 60000, `document.getElementById("wash-status").textContent`); await on("on, tape-style");
    const tape = await last();
    assert.deepEqual([tape.frames, tape.r], [plain.frames, 0.75]);
    // the plan is the song's: kept across a reload is the store's work; here: the keys off again, nothing left
    await js(`document.getElementById("wash-faster").click()`); await js(`document.getElementById("wash-stop").click()`);
    await key(-1); await key(3); await pick("spd-pitch", "tape");
    assert.match(await note(), /^no speed baked/);
    assert.equal(await js(`document.getElementById("spd-note").classList.contains("error")`), false);
  }, async () => { // (stopped half way: no key left lit, the audition stopped, the speed at x 1: the checks after it upload)
    await js(`(async () => { for (const b of document.querySelectorAll('#spd-keys button[aria-pressed="true"]')) b.click();
      const s = document.getElementById("spd-pitch"); s.value = "tape"; s.dispatchEvent(new Event("change", { bubbles: true }));
      const m = await import("/sp-1ll/washpanel.mjs"); await m.stop(); m.state().spd = 3; m.show(); })()`);
  });
  await check("the wash under a storm: a full-length song (4 stereo stems, 4.4 min), every wash control and the level selector moved many times a second for over a minute of audio: frames still flow, it still sounds, no error", async () => {
    while (await js(`!!document.querySelector("#stems button.rm")`)) await js(`document.querySelector("#stems button.rm").click()`);
    const { root } = await cdp("DOM.getDocument");
    const { nodeId } = await cdp("DOM.querySelector", { nodeId: root.nodeId, selector: "#files" });
    await cdp("DOM.setFileInputFiles", { nodeId, files: LONG });
    await until(`/^4 stems, 4:2/.test(document.getElementById("stem-status").textContent)`, "the long song's 4 stems", 180000);
    await js(`[...document.querySelectorAll("#lofi + .hw-sel button")].find((b) => b.textContent === "24k").click()`);
    for (const g of [1, 2, 3]) await js(`(() => { const x = document.getElementById("wash-g${g}"); x.value = 255; x.dispatchEvent(new Event("change")); })()`);
    // a fourth stem in the wash: 7 levels at most (28 tracks a song), 8 again with it out
    { const opts = () => js(`document.getElementById("wash-levels").options.length`), g0 = (v) => js(`(() => { const x = document.getElementById("wash-g0"); x.value = ${v}; x.dispatchEvent(new Event("change")); })()`);
      assert.equal(await opts(), 8); await g0(200); await sleep(100); assert.equal(await opts(), 7, "4 washed stems: 7 levels"); await g0(0); await sleep(100); assert.equal(await opts(), 8); }
    await js(`document.getElementById("wash-play").click()`);
    await until(`window.__wp().on && window.__wp().runs > 5`, "the audition of the long song", 240000);
    // the storm, in the page: a change every few ms, on a random knob, selector or page, for 65 s and until 3000 are made
    // (the count is the storm's size, not the machine's speed: 65 s make about 4600 at a load of 3 and made 2756 at a
    // load of 26 on 16 cores, where 3000 then take 71 s; it gives up at 240 s)
    await js(`window.__storm = (async () => { let seed = 7; const rnd = () => (seed = (seed * 1103515245 + 12345) >>> 0) / 4294967296, t0 = performance.now(); let n = 0;
      while (performance.now() - t0 < 65000 || (n < 3000 && performance.now() - t0 < 240000)) {
        for (let k = 0; k < 4; k++) { const r = rnd();
          if (r < 0.06) { const b = [...document.querySelectorAll("#wash-pages button")]; b[Math.floor(rnd() * b.length)].click(); }
          else if (r < 0.2) { const x = [...document.querySelectorAll("#wash-stops button, #wash-layers button, #wash-group input")]; x[Math.floor(rnd() * x.length)].click(); }
          else if (r < 0.24) { const e = document.getElementById("wash-scene"); if (e) { e.dispatchEvent(new PointerEvent("pointerdown", { pointerId: 1, bubbles: true })); e.dispatchEvent(new PointerEvent("pointerup", { pointerId: 1, bubbles: true })); } }
          else { const x = [...document.querySelectorAll("#wash input[data-knob], #wash-fader")], e = x[Math.floor(rnd() * x.length)]; e.value = Math.floor(rnd() * 256); e.dispatchEvent(new Event("change")); }
          n++; }
        await new Promise((r) => setTimeout(r, 4));
      }
      return [n, Math.round((performance.now() - t0) / 1000)]; })()`);
    // meanwhile, by the mouse: the stems' amounts and a point of the cut curve ("cut": its second) dragged up and down (a stem in and out of the wash: the plate is drawn again at the release)
    const knobAt = (id) => js(`(() => { const k = "${id}" === "cut" ? document.querySelectorAll("#wash-cut-box .cp")[1] : document.getElementById("${id}")?.nextElementSibling; if (!k) return null; k.scrollIntoView({ block: "center" }); const b = k.getBoundingClientRect(); return b.width ? [b.x + b.width / 2, b.y + b.height / 2] : null; })()`);
    const dragKnob = async (id, dy) => { const r = await knobAt(id); if (!r) return false;
      await cdp("Input.dispatchMouseEvent", { type: "mousePressed", x: r[0], y: r[1], button: "left", buttons: 1, clickCount: 1 });
      for (let k = 1; k <= 5; k++) await cdp("Input.dispatchMouseEvent", { type: "mouseMoved", x: r[0], y: r[1] + dy * k / 5, button: "left", buttons: 1 });
      await cdp("Input.dispatchMouseEvent", { type: "mouseReleased", x: r[0], y: r[1] + dy, button: "left", buttons: 0, clickCount: 1 });
      return true; };
    let drags = 0; // (for 50 s and until 101 are made, as the storm's count: a slow machine made 97 in 50 s; it gives up at 200 s)
    for (const t0 = Date.now(); Date.now() - t0 < 50000 || (drags <= 100 && Date.now() - t0 < 200000);) { drags += await dragKnob(["wash-g0", "wash-g1", "wash-g2", "wash-g3", "cut"][drags % 5], [90, -70, 150, -150][(drags >> 1) % 4]) ? 1 : 0; await sleep(120); }
    const [n, stormSecs] = await js(`window.__storm`);
    console.log(`     (the storm: ${n} changes in ${stormSecs} s)`);
    assert.ok(n >= 3000, `${n} changes in ${stormSecs} s`); // (in the page, beside the mouse's drags)
    assert.ok(drags > 100, `${drags} drags of the amounts and the cut curve`);
    // a drag does move them: an amount from the top, dragged down; the curve's point from the top, dragged down
    await js(`Promise.all([import("/sp-1ll/wash.mjs"), import("/sp-1ll/washpanel.mjs")]).then(([m, p]) => { p.wash().cut = m.cutDef(); p.show(); })`);
    assert.ok(await dragKnob("cut", 40), "cut: no point to hold");
    { const db = await js(`import("/sp-1ll/washpanel.mjs").then((m) => m.wash().cut.pts[1].db)`); assert.ok(db < -5 && db > -40, `the cut point dragged down: ${db} dB`); }
    await js(`Promise.all([import("/sp-1ll/wash.mjs"), import("/sp-1ll/washpanel.mjs")]).then(([m, p]) => { p.wash().cut = m.cutDef(); p.show(); })`);
    for (const id of ["wash-g1"]) {
      await js(`(() => { const x = document.getElementById("${id}"); x.value = 255; x.dispatchEvent(new Event("change")); })()`);
      assert.ok(await dragKnob(id, 60), `${id}: no knob`);
      const v = await js(`Number(document.getElementById("${id}").value)`);
      assert.ok(v < 255 && v > 0, `${id} dragged down: ${v}`);
    }
    for (const g of [1, 2, 3]) await js(`(() => { const x = document.getElementById("wash-g${g}"); x.value = 255; x.dispatchEvent(new Event("change")); })()`);
    assert.equal(await js(`window.__wp().error || ""`), "");
    assert.ok(!(await js(`document.getElementById("wash-status").classList.contains("error")`)), await js(`document.getElementById("wash-status").textContent`));
    assert.ok(await js(`window.__wp().on`), "still playing");
    await js(`for (const e of document.querySelectorAll("#wash-group input")) if (e.checked !== (/^wash-g[123]$/.test(e.id))) e.click()`); // the group as before the storm, no mute
    const r0 = await js(`window.__wp().runs`), p0 = await js(`window.__wp().pos`);
    await js(`document.getElementById("wash-fader").value = 255; document.getElementById("wash-fader").dispatchEvent(new Event("change"))`);
    await sleep(1500);
    const r1 = await js(`window.__wp().runs`);
    assert.ok(r1 - r0 > 10 && r1 - r0 < 25, `frames flow at the song's speed: ${r1 - r0} reports in 1.5 s`); // 12.5 a second
    assert.ok(p0 > 24000 * 60, `over a minute played: ${p0}`);
    assert.ok(await js(`window.__wp().peak.some((p) => p > 0)`), "it sounds");
    // the number of levels changed while it plays: it goes on where it is (a short fade, the windows filled), the stems not fetched again
    await js(`(() => { const e = document.getElementById("wash-levels"); e.value = "6"; e.dispatchEvent(new Event("change")); })()`);
    await until(`window.__wp().on && !window.__wp().busy && window.__wp().runs > ${r1} + 10 && window.__wp().pos > ${p0}`, "it plays on with 6 levels", 20000);
    assert.equal(await js(`document.querySelectorAll("#wash-stops button").length`), 7);
    assert.equal(await js(`window.__wp().error || ""`), "");
    // a seek far into the long song while it plays: there within a second, and it sounds
    await js(`import("/sp-1ll/washpanel.mjs").then((m) => m.seek(0.8))`);
    await until(`window.__wp().pos > 0.79 * window.__wp().frames && window.__wp().peak.some((p) => p > 0)`, "a seek to 80 %", 5000);
    await js(`document.getElementById("wash-play").click()`);
    await until(`!window.__wp().on`, "stopped");
    for (const g of [1, 2, 3]) await js(`(() => { const x = document.getElementById("wash-g${g}"); x.value = 0; x.dispatchEvent(new Event("change")); })()`);
    await js(`(() => { const e = document.getElementById("wash-levels"); e.value = "4"; e.dispatchEvent(new Event("change")); })()`);
    await shortSong();
    assert.match(await js(`document.getElementById("stem-status").textContent`), /^2 stems, 0:12 at 48 khz\. can't decode broken\.wav: /);
    assert.deepEqual(await js(`[document.querySelectorAll("#stems > li").length, document.getElementById("stem-status").classList.contains("error")]`), [2, true]);
  }, async () => { await washAsNew(); await shortSong(); });

  await check("panels: no native select or file input shows, each drawn as ours; every control reachable; lit selectors work", async () => {
    const bad = await js(`[...document.querySelectorAll("select, input[type=file], input[data-knob]")].filter((e) => { const r = e.getBoundingClientRect();
      return e.checkVisibility() && (r.width > 1 || r.height > 1); }).map((e) => e.id || e.ariaLabel)`);
    assert.deepEqual(bad, []);
    assert.deepEqual(await js(`[...document.querySelectorAll("select")].filter((s) => !s.nextElementSibling?.classList.contains("hw-sel")).map((s) => s.id || s.ariaLabel)`), []);
    assert.deepEqual(await js(`[...document.querySelectorAll("input[type=file]")].filter((f) => !f.nextElementSibling?.matches("button.hw-file")).map((f) => f.id)`), []);
    // no -/+ stepper anywhere: every long list is a readout that opens a lit menu
    assert.deepEqual(await js(`[...document.querySelectorAll(".enc, button")].filter((b) => b.matches(".enc") || /^[−+-]$/.test(b.textContent.trim())
      || / (previous|next)$/.test(b.ariaLabel || "")).map((b) => b.ariaLabel || b.className)`), []);
    assert.ok(await js(`[...document.querySelectorAll("select")].filter((s) => s.nextElementSibling.matches(".menu-sel")).every((s) => s.nextElementSibling.querySelector("button.pick"))`));
    assert.ok(await js(`document.querySelectorAll(".hw-sel.menu-sel").length`) >= 5);
    // every control of the old form, by id: shown itself, or through its key / selector / knob (state-hidden ones excepted)
    const IDS = ["play", "files", "mix", "bpm", "tap", "x2", "half", "match", "db-beat-", "db-beat+", "db-ms-", "db-ms+", "bpb", "key", "stretch",
      "chord-type", "nt-mode", "nt-thr", "nt-run", "title", "artist", "lofi", "bits", "upload", "folder", "batch-run", "batch-cancel",
      "connect", "match-default", "project", "preset-export", "preset-import", "scene-add", "item-pick", "item-add", "sep-add", "jam-pick", "jam-add",
      "set-export", "set-import", "set-upload", "pool-create", "tune-read", "tune-write", "tune-reset", "tune-export", "tune-import"];
    const gone = await js(`${JSON.stringify(IDS)}.filter((id) => { const e = document.getElementById(id); if (!e) return true;
      const shown = (x) => x && x.checkVisibility() && x.getBoundingClientRect().width > 1;
      return !(shown(e) || shown(e.nextElementSibling)); })`);
    assert.deepEqual(gone, []);
    // a lit selector sets its select: bits 12, then back
    await js(`[...document.querySelectorAll("#bits + .hw-sel button")].find((b) => b.textContent === "12").click()`);
    assert.equal(await js(`document.getElementById("bits").value`), "12");
    assert.equal(await js(`document.querySelector("#bits + .hw-sel [aria-pressed=true]").textContent`), "12");
    await js(`[...document.querySelectorAll("#bits + .hw-sel button")].find((b) => b.textContent === "16").click()`);
  });

  await check("simple unsets nothing: a pan set in advanced is in the song uploaded from simple; a hidden warning lights the key by the switch, which opens advanced", async () => {
    const pan = (key) => js(`document.querySelector("[aria-label='drums pan']").dispatchEvent(new KeyboardEvent("keydown", { key: "${key}" }))`);
    await pan("ArrowRight");
    await js(`document.querySelector("#view [data-v=simple]").click()`);
    assert.equal(await shown("[aria-label='drums pan'], .col4 .path, .presetbar"), 0);
    assert.equal(await shown(".col4 .macbtn"), 2, "a stem's macro stays, for its preset pick");
    assert.equal(await shown("[aria-label='drums macro preset']"), 1);
    await until(`!document.getElementById("upload").disabled`, "upload ready");
    const n0 = await js(`window.__packed.length`);
    await js(`document.getElementById("upload").click()`);
    await until(`window.__packed.length > ${n0} && /^uploaded/.test(document.getElementById("up-status").textContent)`, "uploaded from simple", 60000, UP_STATUS);
    const h = G.parseSongHeader(Uint8Array.from(await js(`[...window.__packed[${n0}]]`)));
    assert.deepEqual(h.pan.map((p) => Math.round(p * 31)), [1, 0, 0, 0]);
    await pan("ArrowLeft");
    // a tuning edit that can't be written, its drawer hidden
    const led2 = `document.querySelector('#tune-fields [data-i="${TUNE.I.led_2}"]')`, mark = `document.getElementById("view-warn")`;
    const cpu = await js(`!document.getElementById("cpu-warn").hidden`);
    await js(`${led2}.dispatchEvent(new KeyboardEvent("keydown", { key: "ArrowDown", bubbles: true }))`);
    await until(`!${mark}.hidden`, "the marker lit");
    assert.equal(await js(`${mark}.textContent`), cpu ? "cpu budget" : "device tuning warning");
    assert.ok(await js(`${mark}.checkVisibility() && ${mark}.matches(".k.refused")`));
    if (!cpu) assert.match(await js(`${mark}.title`), /^can't write: led_1\.\.led_8/);
    await js(`${mark}.click()`);
    assert.equal(await js(`document.body.dataset.view`), "advanced");
    assert.equal(await js(`${mark}.hidden`), true);
    assert.equal(await js(`document.activeElement.dataset.v`), "advanced");
    assert.equal(await shown("#tune-status"), 1);
    await js(`${led2}.dispatchEvent(new KeyboardEvent("keydown", { key: "ArrowUp", bubbles: true }))`);
    assert.equal(await js(`document.getElementById("tune-status").classList.contains("error")`), false);
  });

  await check("the summary: a card a fader, the wash and the master for the loaded song; the processor check has asked the engine and lists what it refuses; a set setting changes both", async () => {
    // (the wash checks before this one turned bake on, which takes the set's pad mode to granular: back to the device's default here)
    await js(`(() => { const s = document.getElementById([...document.querySelectorAll("#set-settings label")].find((x) => x.textContent === "function + track").htmlFor); s.value = ""; s.dispatchEvent(new Event("change", { bubbles: true })); })()`);
    await js(`import("/sp-1ll/summary.mjs").then((m) => { window.__sm = m.state; })`);
    // the check of the page as it is now (it has seen every change told: at === asked), finished after `after`; its
    // result and the line drawn are taken in the same moment; one that ended in an error is said
    const smSeen = `(() => { const s = window.__sm(); return { gen: s.gen, done: s.done, asked: s.asked, at: s.at, result: !!s.result, error: s.error, line: document.getElementById("sum-cpu").textContent }; })()`;
    const checked = async (after = -1) => {
      await until(`(() => { const s = window.__sm(); if (s.at !== s.asked || s.done <= ${after} || !(s.result || s.error)) return false;
        window.__smr = { ...s.result, done: s.done, gen: s.gen, error: s.error, line: document.getElementById("sum-cpu").textContent }; return true; })()`, "the summary's check of the page as it is", 60000, smSeen);
      const { error, ...r } = await js(`window.__smr`);
      assert.equal(error, "", `the check ended in an error: ${r.line}`);
      return r;
    };
    const cards = () => js(`[...document.querySelectorAll("#sum-chain > li")].map((li) => [li.querySelector("h3").textContent, ...[...li.querySelectorAll("dt")].map((d) => d.textContent + "=" + d.nextElementSibling.textContent)])`);
    const pad = (v) => js(`(() => { const l = [...document.querySelectorAll("#set-settings label")].find((x) => x.textContent === "function + track");
      const s = document.getElementById(l.htmlFor); s.value = ${JSON.stringify(v)}; s.dispatchEvent(new Event("change")); })()`);
    const r = await checked(), c = await cards(), cap = Math.floor(1333 * TUNE.defaults()[TUNE.I.budget_pct] / 100);
    assert.equal(await shown("#summary"), 1, "in the simple view too");
    assert.deepEqual(c.map((x) => x[0]), ["fader 1: drums", "fader 2: vocals", "fader 3", "fader 4", "wash", "master"]);
    assert.ok(c[0].some((t) => /^source=groove-drums\.wav \(drums\)/.test(t)) && c[0].some((t) => /^chain=/.test(t)) && c[0].some((t) => /^function \+ track=chord 1 /.test(t)), c[0].join(" | "));
    assert.ok(c[5].some((t) => /^volume keys=vol\+ \/ vol-: the master volume/.test(t)), c[5].join(" | "));
    assert.ok(r.cap === cap && r.rest > 0 && r.rest <= cap && r.all >= r.rest && r.runs > 3, JSON.stringify(r));
    assert.match(r.line, new RegExp(`^the model at rest: ${r.rest.toLocaleString("en-US")} of ${cap.toLocaleString("en-US")} cycles a frame`));
    const rows = await js(`[...document.querySelectorAll("#sum-refused > li")].map((e) => e.textContent)`);
    assert.equal(rows.length, r.refused.length + (r.more ? 1 : 0));
    r.refused.forEach((x, i) => assert.ok(rows[i].startsWith(x.labels.join(" + ") + ": refused."), rows[i]));
    // the set's pad mode: the function rows are the granular map's, and the check runs again on that set
    await pad("granular");
    const g = await checked(r.done), gc = await cards();
    assert.ok(gc[1].some((t) => /^function \+ fader=granulate \(default\)/.test(t)) && gc[5].some((t) => /^grains=/.test(t)), gc[1].join(" | "));
    assert.notEqual(g.all, r.all, "another set, another worst case");
    // the set changed while a check runs: that check is dropped (not counted, not drawn), the line is the newer one's
    await pad("");
    await until(`window.__sm().gen > ${g.gen} && /^asking the engine/.test(document.getElementById("sum-cpu").textContent)`, "the next check running", 10000, smSeen);
    await pad("granular");
    assert.equal(await js(`window.__sm().done`), g.done, "none finished meanwhile");
    const g2 = await checked(g.done);
    assert.deepEqual([g2.done, g2.all, g2.line], [g.done + 1, g.all, g.line], "one check finished, the granular set's, and its line shown");
    await pad("");
    const back = await checked(g2.done);
    assert.deepEqual([back.all, back.line], [r.all, r.line], "the first set again: its check");
  });

  await check("no horizontal overflow at 1440, 1280, 1100", async () => {
    for (const W of [1440, 1280, 1100]) {
      await cdp("Emulation.setDeviceMetricsOverride", { width: W, height: 1000, deviceScaleFactor: 1, mobile: false });
      await sleep(200);
      const over = await js(`(() => { const iw = document.documentElement.clientWidth, out = [];
        for (const e of document.querySelectorAll("body *")) { const r = e.getBoundingClientRect();
          if (r.width && e.checkVisibility() && !e.closest(".dev") && (r.right > iw + 0.5 || r.left < -0.5)) out.push(e.tagName + "." + e.className); }
        if (document.documentElement.scrollWidth > iw) out.push("scrollWidth " + document.documentElement.scrollWidth);
        return out.slice(0, 5); })()`);
      assert.deepEqual(over, [], `at ${W}`);
    }
    await cdp("Emulation.clearDeviceMetricsOverride");
  });
  // ==== set tempo (settempo.mjs): the plate, a song's ratio and shift in its upload, the key check ====
  await check("set tempo: the plate sets the project tempo; out of the stretcher's reach is said before the upload; a song at 3:2 with a shift is uploaded that way, its row reads its own tempo and ratio back; a plan's tempo comes and goes with its song; a key clash names the shift that fits", async () => {
    const ST = await import("../sp-1ll/settempo.mjs");
    const val = (id) => js(`document.getElementById("${id}").value`), txt = (id) => js(`document.getElementById("${id}").textContent`);
    const put = (sel, v) => js(`(() => { const e = document.querySelector(${JSON.stringify(sel)}); e.value = ${JSON.stringify(String(v))}; e.dispatchEvent(new Event("change", { bubbles: true })); })()`);
    const picked = (sel) => js(`document.querySelector(${JSON.stringify(sel)}).selectedOptions[0].textContent`);
    const rows = () => js(`[...document.querySelectorAll("#st-songs > li")].map((li) => [...li.querySelectorAll(".muted")].map((m) => m.textContent).join(" | "))`);
    const project0 = await val("project");
    await js(`(() => { for (const b of [...document.querySelectorAll("#stems .rm")].reverse()) b.click(); })()`);
    await cdp("DOM.setFileInputFiles", { nodeId: (await cdp("DOM.querySelector", { nodeId: (await cdp("DOM.getDocument")).root.nodeId, selector: "#files" })).nodeId, files: [wav, vox] });
    await until(`document.querySelectorAll("#stems li").length === 2 && /^detected/.test(document.getElementById("detect-status").textContent)`, "detection");
    await js(`document.getElementById("title").value = "half time"`);
    const bpm = +(await val("bpm"));
    assert.equal(await txt("bpm-src"), "detected"); assert.equal(await txt("db-src"), "detected");
    await js(`document.getElementById("db-ms+").click()`);
    assert.equal(await txt("db-src"), "by hand");
    // the set tempo is the project tempo; at 60 a 117 bpm song counts 2:1
    await put("#st-bpm", 60);
    assert.equal(await val("project"), "60");
    assert.equal(await js(`document.getElementById("ratio-row").hidden`), false);
    const auto = ST.fmtPct(ST.stretchPct(bpm, 60, 2));
    assert.equal(await picked("#ratio"), "auto: 2:1");
    assert.deepEqual(await js(`[...document.getElementById("ratio").options].map((o) => [o.textContent, o.dataset.note, o.disabled])`),
      [["auto: 2:1", auto, false], ...ST.candidates(bpm, 60).map((c) => [c.name, ST.fmtPct(c.pct), !ST.reaches(bpm, 60, c.ratio, 0)])]);
    assert.equal(await txt("stretch-note"), `${bpm.toFixed(2)} -> 120 bpm (${auto.replace("−", "-")})`);
    assert.equal(await js(`document.querySelector("#ratio + .hw-sel .ro").textContent`), "auto: 2:1", "drawn as a readout");
    // stored original: no ratio, no shift
    await put("#stretch", "original");
    assert.equal(await js(`document.getElementById("ratio-row").hidden`), true);
    await put("#stretch", "stretched");
    // 1:1 by hand: to nearly double. the shifts that would take it past double are off; the set tempo moved under it is
    // said at once, with what to change, and the upload key is off
    await put("#ratio", 1);
    assert.deepEqual(await js(`[...document.getElementById("shift").options].map((o) => [+o.value, o.disabled])`), [-6, -5, -4, -3, -2, -1, 0, 1, 2, 3, 4, 5, 6].map((n) => [n, !ST.reaches(bpm, 60, 1, n)]));
    assert.ok(!ST.reaches(bpm, 60, 1, 2) && ST.reaches(bpm, 60, 1, 0), "the test's song: some shifts out of reach at 1:1");
    await until(`!document.getElementById("upload").disabled`, "upload ready");
    await put("#st-bpm", 55);
    assert.equal(await txt("shift-note"), ST.tooFar("half time", 0));
    assert.ok(await js(`document.getElementById("shift-note").classList.contains("error") && document.getElementById("upload").disabled`), "said, and no upload");
    // the set tempo at two thirds of the song's: 3:2 by hand
    const set = Math.round(bpm / 1.5), pct = ST.fmtPct(ST.stretchPct(bpm, set, 1.5));
    await put("#st-bpm", set);
    await put("#ratio", 1.5);
    assert.equal(await txt("shift-note"), "");
    assert.equal(await txt("stretch-note"), `${bpm.toFixed(2)} -> ${+(set * 1.5).toFixed(2)} bpm (${pct.replace("−", "-")})`);
    const detected = (await txt("key-src")).match(/^detected: ([a-g]#?) (major|minor)/);
    assert.ok(detected, "the key says detected");
    const key0 = G.keyByte(detected[1] + (detected[2] === "minor" ? "m" : ""));
    await put("#shift", 2);
    assert.equal(await picked("#shift"), "+2 st");
    await until(`!document.getElementById("upload").disabled`, "upload ready");
    const n0 = await js(`window.__packed.length`);
    await js(`document.getElementById("upload").click()`);
    await until(`window.__packed.length > ${n0} && /^uploaded/.test(document.getElementById("up-status").textContent)`, "uploaded at 3:2, shifted", 90000, UP_STATUS);
    const h = G.parseSongHeader(Uint8Array.from(await js(`[...window.__packed[${n0}]]`)));
    assert.equal(h.bpm, set); assert.ok(Math.abs(h.orig_bpm - bpm / 1.5) < 0.001, `counted at ${h.orig_bpm}`);
    assert.equal(h.tflags & 0x1F, G.T_STRETCH | G.T_GRID); assert.equal(h.tflags >> 5, 3, "the ratio's place: 3:2");
    assert.ok(Math.abs(h.frames - 12 * 48000 * bpm / (set * 1.5)) <= 505, `12 s -> ${h.frames} frames`);
    assert.equal(h.key, ST.transpose(key0, 2), "the key moved with the shift");
    await until(`!document.getElementById("upload").disabled`, "the library read");
    assert.equal(await picked("#shift"), "no shift", "the plan is in the header now");
    assert.equal(await picked("#ratio"), "as stored: 3:2", "and the ratio: the stems still here are counted as the card's song");
    assert.equal(await txt("stretch-note"), `${bpm.toFixed(2)} -> ${+(set * 1.5).toFixed(2)} bpm (${pct.replace("−", "-")})`);
    // into the set list twice: its row reads the card: the song's own tempo, the ratio it is stored at, the stretch of
    // its audio (the song panel's number)
    await js(`(() => { for (const b of [...document.querySelectorAll("#set-items button")].filter((b) => b.textContent === "remove").reverse()) b.click(); })()`);
    for (let k = 0; k < 2; k++) await js(`(() => { const p = document.getElementById("item-pick"); p.value = [...p.options].filter((o) => o.textContent === "half time").at(-1).value; document.getElementById("item-add").click(); })()`);
    const keyName = ST.keyLabel(h.key);
    assert.deepEqual(await rows(), Array(2).fill(`tempo detected, 3:2 ${pct} · key detected: ${keyName} · stored this way`));
    assert.equal(await js(`document.querySelector("#st-songs input[type=number]").value`), bpm.toFixed(2), "the song's own tempo");
    assert.equal(await picked(`#st-songs > li:nth-child(1) select[aria-label^="ratio of"]`), "as stored: 3:2");
    assert.deepEqual(await js(`[...document.querySelector('#st-songs select[aria-label^="ratio of"]').options].slice(1).map((o) => o.dataset.note)`), ST.candidates(ST.ownTempo(h), set).map((c) => ST.fmtPct(c.pct)), "every ratio from the song's own tempo");
    assert.match(await txt("st-status"), /^the most a song is stretched: /);
    // the second by hand a semitone up: a clash, the smallest shift that fits said; taken, it is gone
    await put(`#st-songs > li:nth-child(1) select[aria-label^="shift of"]`, 1); // (the plan is by title: both rows move)
    assert.deepEqual(await rows(), Array(2).fill(`tempo detected, 3:2 ${pct} · key detected: ${ST.keyLabel(ST.transpose(h.key, 1))} · to store it this way, drop its stems again and upload`));
    await put(`#st-songs > li:nth-child(1) select[aria-label^="shift of"]`, 0);
    await put(`#st-songs > li:nth-child(1) select[aria-label^="key of"]`, ST.transpose(h.key, 1));
    assert.match((await rows())[0], new RegExp(`key by hand: ${ST.keyLabel(ST.transpose(h.key, 1))}`));
    await put(`#st-songs > li:nth-child(1) select[aria-label^="key of"]`, "");
    // a tempo by hand in the list is in the song panel of the song of that title at once, leaves with the title, and is
    // back with it; cleared, the detected one is back
    const tempo = () => Promise.all([val("bpm"), txt("bpm-src")]), retitle = (t) => js(`(() => { const e = document.getElementById("title"); e.value = ${JSON.stringify(t)}; e.dispatchEvent(new Event("change", { bubbles: true })); })()`);
    await put(`#st-songs > li:nth-child(1) input[type=number]`, 61);
    assert.match((await rows())[0], new RegExp(`^tempo by hand, 3:2 ${ST.fmtPct(ST.stretchPct(61, set, 1.5)).replace("+", "\\+")} `));
    assert.deepEqual(await tempo(), ["61.00", "by hand"]);
    await retitle("another song");
    assert.deepEqual(await tempo(), [bpm.toFixed(2), "detected"], "not this song's plan");
    await retitle("half time");
    assert.deepEqual(await tempo(), ["61.00", "by hand"]);
    // split the difference over the set's songs at their ratios (the loaded one is one of them)
    await js(`document.getElementById("st-split").click()`);
    const want = ST.splitTempo([{ bpm: 61, ratio: 1.5 }, { bpm: 61, ratio: 1.5 }]);
    assert.equal(want, 40.67);
    assert.equal(+(await val("st-bpm")), want); assert.equal(+(await val("project")), want);
    await put(`#st-songs > li:nth-child(1) input[type=number]`, "");
    assert.match((await rows())[0], /^tempo detected, /);
    assert.deepEqual(await tempo(), [bpm.toFixed(2), "detected"]);
    await put("#st-bpm", set);
    // another song after them, its key by hand a semitone above: a clash under it, and the shift that fits; taken, it is gone
    await js(`document.getElementById("title").value = "second"`); // (the same stems under another title: a song with a grid, whatever the card had)
    const n1 = await js(`window.__packed.length`);
    await js(`document.getElementById("upload").click()`);
    await until(`window.__packed.length > ${n1} && /^uploaded/.test(document.getElementById("up-status").textContent) && !document.getElementById("upload").disabled`, "the second song uploaded", 90000, UP_STATUS);
    await js(`(() => { const p = document.getElementById("item-pick"); p.value = [...p.options].filter((o) => o.textContent === "second").at(-1).value; document.getElementById("item-add").click(); })()`);
    const third = "#st-songs > li:nth-child(3)";
    await put(`${third} select[aria-label^="key of"]`, ST.transpose(h.key, 1));
    assert.match((await rows())[2], new RegExp(`key by hand: ${ST.keyLabel(ST.transpose(h.key, 1))}.* \\| key clash with half time \\(${keyName}\\) before it\\.`));
    assert.match((await rows())[2], new RegExp(`shift −1 st \\(${keyName}\\) fits\\.$`));
    await put(`${third} select[aria-label^="shift of"]`, -1);
    assert.doesNotMatch((await rows())[2], /key clash/);
    await put(`${third} select[aria-label^="shift of"]`, 0);
    await put(`${third} select[aria-label^="key of"]`, "");
    // no overflow in the plate or the song's row at the test's widths
    for (const W of [1400, 900]) {
      await cdp("Emulation.setDeviceMetricsOverride", { width: W, height: 1000, deviceScaleFactor: 1, mobile: false });
      const over = await js(`(() => { const out = []; for (const p of [document.querySelector("[aria-label='set tempo']"), document.getElementById("stretch-row")]) { const r = p.getBoundingClientRect();
        for (const e of p.querySelectorAll("*")) { const q = e.getBoundingClientRect(); if (q.width && e.checkVisibility() && !e.classList.contains("sr") && (q.right > r.right + 0.5 || q.left < r.left - 0.5)) out.push(e.id || e.className || e.tagName); } }
        return out; })()`);
      assert.deepEqual(over, [], `at ${W}`);
    }
    await cdp("Emulation.clearDeviceMetricsOverride");
    await js(`(() => { for (const b of [...document.querySelectorAll("#set-items button")].filter((b) => b.textContent === "remove").reverse()) b.click(); })()`);
    await put("#project", project0);
  });
  await check("the wash audition: a start called off at any of its points leaves the next start whole, on the first play after a page load and on a later one; after an error line the next play plays, with no reload", async () => {
    const ready = `document.readyState === "complete" && document.getElementById("key").options.length === 25 && !!document.getElementById("cpu-stems")`;
    const cold = async () => { // a page just loaded, the short song in it, nothing played yet
      await cdp("Page.reload"); await sleep(300); await until(ready, "page ready again");
      await cdp("DOM.setFileInputFiles", { nodeId: (await cdp("DOM.querySelector", { nodeId: (await cdp("DOM.getDocument")).root.nodeId, selector: "#files" })).nodeId, files: [wav, vox] });
      await until(`/^2 stems/.test(document.getElementById("stem-status").textContent)`, "the short song", 60000);
      await js(`import("/sp-1ll/washpanel.mjs").then((m) => { window.__wp = m.state; })`);
      await until(`!document.getElementById("wash-play").disabled`, "the wash plate ready");
      // the points of a start, each a place where stop can be pressed: window.__off names the one armed
      await js(`(() => { const stop = (at) => { if (window.__off !== at) return; window.__off = ""; window.__offs = (window.__offs || 0) + 1; document.getElementById("wash-stop").click(); };
        new MutationObserver(() => { if (/^measuring the levels/.test(document.getElementById("wash-status").textContent)) stop("worklet"); }).observe(document.getElementById("wash-status"), { childList: true, characterData: true, subtree: true });
        const resume = AudioContext.prototype.resume;
        AudioContext.prototype.resume = function () { return resume.call(this).then(() => { stop("resume"); if (window.__off === "yield") setTimeout(() => stop("yield")); }); };
        const send = MessagePort.prototype.postMessage; // (and a load the audio thread cannot take, for the error line)
        MessagePort.prototype.postMessage = function (m, ...rest) { if (m?.op === "load" && window.__badLoad) { window.__badLoad = false; m = { ...m, stems: null }; } return send.call(this, m, ...rest); };
        window.__stop = stop; })()`);
    };
    const idle = () => until(`!window.__wp().busy && !window.__wp().on`, "the start called off", 60000, `document.getElementById("wash-status").textContent`);
    // a start, called off at a point: nothing plays; then play: frames flow and the position moves
    const callOff = async (at, when) => {
      const n0 = await js(`window.__offs || 0`);
      await js(`window.__off = ${JSON.stringify(at)}; document.getElementById("wash-play").click(); window.__stop("stems")`); // ("stems": stop in the task of the play press, the line at "getting the stems…")
      if (at === "on") { await until(`window.__wp().on`, "on", 60000); await js(`window.__stop("on")`); }
      await until(`(window.__offs || 0) === ${n0 + 1}`, `stop pressed at "${at}" (${when})`, 60000, `document.getElementById("wash-status").textContent`);
      await idle();
      await sleep(150);
      assert.equal(await js(`window.__wp().on`), false, `${when}, called off at "${at}": stays off`);
      await js(`document.getElementById("wash-play").click()`);
      const seen = `JSON.stringify([document.getElementById("wash-status").textContent, window.__wp().runs, window.__wp().pos])`;
      await until(`window.__wp().on && window.__wp().runs > 5 && window.__wp().pos > 2000`, `${when}, called off at "${at}": the next play plays`, 20000, seen);
      await js(`document.getElementById("wash-stop").click()`); await idle();
    };
    const POINTS = ["stems", "worklet", "resume", "yield", "on"];
    for (const at of POINTS) { await cold(); await callOff(at, "the first play"); }
    for (const at of POINTS) await callOff(at, "a later play");
    // an error line (the audio thread could not take a load): said, and the next play plays
    await js(`window.__badLoad = true; document.getElementById("wash-play").click()`);
    await until(`/^the audition stopped: /.test(document.getElementById("wash-status").textContent)`, "the error line", 20000, `document.getElementById("wash-status").textContent`);
    assert.equal(await js(`window.__wp().on || document.getElementById("wash-play").getAttribute("aria-pressed") === "true"`), false, "an audition that failed is shown off");
    await js(`document.getElementById("wash-play").click()`);
    await until(`window.__wp().on && window.__wp().runs > 5 && window.__wp().pos > 2000`, "after the error line the next play plays", 20000, `document.getElementById("wash-status").textContent`);
    await js(`document.getElementById("wash-stop").click()`); await idle();
  });
  await check("baked speeds: a song's plan (its keys, pitch kept, the method) is there after a reload, with the song loaded again", async () => {
    const ready = `document.readyState === "complete" && document.getElementById("key").options.length === 25 && !!document.getElementById("cpu-stems")`;
    const shown = () => js(`JSON.stringify([[...document.querySelectorAll('#spd-keys button[aria-pressed="true"]')].map((b) => b.textContent), document.getElementById("spd-pitch").value, document.getElementById("spd-method").value, document.getElementById("spd-method-row").hidden, document.getElementById("spd-note").textContent.split(" · ")[0]])`);
    const load = async () => {
      await cdp("DOM.setFileInputFiles", { nodeId: (await cdp("DOM.querySelector", { nodeId: (await cdp("DOM.getDocument")).root.nodeId, selector: "#files" })).nodeId, files: [wav, vox] });
      await until(`/^2 stems/.test(document.getElementById("stem-status").textContent)`, "the short song", 60000);
    };
    const pick = (id, v) => js(`(() => { const s = document.getElementById("${id}"); s.value = ${JSON.stringify(v)}; s.dispatchEvent(new Event("change", { bubbles: true })); })()`);
    assert.equal(await shown(), JSON.stringify([[], "tape", "vocoder", true, "no speed baked: every step is played live on the device (it resamples; a step with no room is refused)."]));
    await js(`document.getElementById("spd-k-2").click(); document.getElementById("spd-k1").click()`); await pick("spd-pitch", "kept"); await pick("spd-method", "overlap-add on drums");
    const want = JSON.stringify([["x 0.67", "x 1.33"], "kept", "overlap-add on drums", false, "pitch kept"]);
    assert.equal(await shown(), want);
    await cdp("Page.reload"); await sleep(300); await until(ready, "page ready again");
    assert.equal(JSON.parse(await shown())[4], "", "no song: no size line");
    await load();
    await until(`document.querySelectorAll('#spd-keys button[aria-pressed="true"]').length === 2`, "the plan back with its song", 5000, `document.getElementById("spd-note").textContent`);
    assert.equal(await shown(), want);
    await js(`document.getElementById("spd-k-2").click(); document.getElementById("spd-k1").click()`); await pick("spd-pitch", "tape"); await pick("spd-method", "vocoder");
    assert.equal(JSON.parse(await shown())[0].length, 0);
    // stems whose names give no title (drums.wav and so on, in a folder), a title typed after them: the plan is the stems', and is back
    // after a reload with no title typed; a key pressed then changes that plan, and the song of before has no plan of this one
    const four = async () => {
      while (await js(`!!document.querySelector("#stems button.rm")`)) await js(`document.querySelector("#stems button.rm").click()`);
      await js(`document.getElementById("title").value = ""`);
      await cdp("DOM.setFileInputFiles", { nodeId: (await cdp("DOM.querySelector", { nodeId: (await cdp("DOM.getDocument")).root.nodeId, selector: "#files" })).nodeId, files: FOUR });
      await until(`/^4 stems/.test(document.getElementById("stem-status").textContent)`, "the song of four stems", 60000);
    };
    await four();
    assert.equal(await js(`document.getElementById("title").value`), "", "no title from these names");
    await js(`(() => { const t = document.getElementById("title"); t.value = "cut"; t.dispatchEvent(new Event("input", { bubbles: true })); t.dispatchEvent(new Event("change", { bubbles: true })); })()`);
    await js(`document.getElementById("spd-k-2").click(); document.getElementById("spd-k3").click()`); await pick("spd-pitch", "kept");
    const mine = JSON.stringify([["x 0.67", "x 2"], "kept", "vocoder", false, "pitch kept"]);
    assert.equal(await shown(), mine);
    await sleep(300); await cdp("Page.reload"); await sleep(300); await until(ready, "page ready again");
    await four();
    await sleep(300);
    assert.equal(await shown(), mine, "the plan back with the stems, no title typed");
    await js(`document.getElementById("spd-k3").click()`);
    await sleep(300); await cdp("Page.reload"); await sleep(300); await until(ready, "page ready again");
    await load();
    assert.equal(JSON.parse(await shown())[0].length, 0, "the two-stem song has no plan");
    await four();
    await sleep(300);
    assert.equal(await shown(), JSON.stringify([["x 0.67"], "kept", "vocoder", false, "pitch kept"]), "the plan as the key left it");
    await js(`document.getElementById("spd-k-2").click()`); await pick("spd-pitch", "tape");
    assert.equal(JSON.parse(await shown())[0].length, 0);
  });
  await check("the preview with baked speeds: its image carries the plan as it is now (not a kept one from before the keys); a long pack says what it is at; function + rwd plays the step's own tracks, tape-style and pitch kept; stop while it packs leaves it whole", async () => {
    const P = `import("/sp-1ll/preview.mjs")`;
    let X1 = [], AT = []; // the tracks of the loaded song: its stems at x 1, and at the step baked
    const pick = (id, v) => js(`(() => { const s = document.getElementById("${id}"); s.value = ${JSON.stringify(v)}; s.dispatchEvent(new Event("change", { bubbles: true })); })()`);
    const on = (what) => until(`${P}.then((m) => m.state().on && !m.state().busy && m.state().since > 2)`, what, 60000, `document.getElementById("bar").textContent`);
    const stop = async () => { await js(`document.getElementById("stop").click()`); await sleep(300); };
    const byte199 = () => js(`${P}.then((m) => m.state().image[199])`);
    // a step down on the engine (function + rwd, as the rack's keys send them), then: which of the image's tracks its last reads lie in
    // (function held while the engine runs: two of its reports are waited for, since one may have been on its way before the key; the
    // rocker's tap down and up in one task, so its length does not hang on the page's timers: a tap is under 250 ms, a hold is the brake)
    const stepDown = () => js(`Promise.all([${P}, import("/sp-1ll/live.mjs")]).then(async ([m, L]) => {
      const ran = async () => { const n = m.state().since + 2; while (m.state().on && m.state().since < n) await new Promise((r) => setTimeout(r, 10)); };
      m.key(L.K.fn, true); await ran(); m.key(L.K.rwd, true); m.key(L.K.rwd, false); await ran(); m.key(L.K.fn, false); })`);
    const tracks = () => js(`Promise.all([${P}, import("/sp-1ll/song.mjs")]).then(([m, G]) => { const img = m.state().image, t = G.parseBakeTable(img), h = G.parseSongHeader(img);
      const ext = [...h.stems.filter((s) => s.len).map((s, i) => ["x1 stem " + i, s.start, s.len]), ...(t ? t.speeds : []).map((x) => ["step " + x.step + " stem " + x.stem, x.start, x.len])];
      return [...new Set(m.state().stat.reads.slice(-${2 * AT.length}).map((a) => (ext.find((e) => a >= e[1] && a < e[1] + e[2]) || ["other"])[0]))].sort(); })`);
    const sum = () => js(`Promise.all([${P}, import("/sp-1ll/song.mjs")]).then(([m, G]) => { const img = m.state().image, x = G.parseBakeTable(img).speeds[0]; return G.crc32(img.subarray(x.start * 512, (x.start + x.len) * 512)); })`);
    // the engine's last reads lie in these tracks only (waited for: a song's first reads are its header's, and a step lands on a beat)
    const reading = async (want, what) => {
      for (const t0 = Date.now(); Date.now() - t0 < 8000 && JSON.stringify(await tracks()) !== JSON.stringify(want);) await sleep(100);
      const facts = `${P}.then((m) => JSON.stringify({ nacks: m.state().stat.nacks, tflags: m.state().image[31], pos: m.state().stat.pos }))`;
      assert.deepEqual(await tracks(), want, `${what} (${await js(facts)})`);
    };
    const atStep = async (what) => { assert.equal(await js(PADS), "hot cues", "the set's function + track mode at the tap"); await stepDown(); await reading(AT, `${what}: the tracks the engine reads after function + rwd`); };
    // (the song speed's steps are function + rwd / fwd in every set but a chord set, where the rocker is the chords': hot cues here)
    const PADS = `document.getElementById([...document.querySelectorAll("#set-settings label")].find((x) => x.textContent === "function + track").htmlFor).value`;
    const mode = (v) => js(`(() => { const s = document.getElementById([...document.querySelectorAll("#set-settings label")].find((x) => x.textContent === "function + track").htmlFor); s.value = ${JSON.stringify(v)}; s.dispatchEvent(new Event("change", { bubbles: true })); })()`);
    // a song of four stems, and one of two (two slots with no stem: the step lands all the same)
    for (const files of [FOUR, [wav, vox]]) {
    const N = files.length;
    X1 = [...Array(N).keys()].map((i) => `x1 stem ${i}`); AT = [...Array(N).keys()].map((i) => `step -1 stem ${i}`);
    while (await js(`!!document.querySelector("#stems button.rm")`)) await js(`document.querySelector("#stems button.rm").click()`);
    await cdp("DOM.setFileInputFiles", { nodeId: (await cdp("DOM.querySelector", { nodeId: (await cdp("DOM.getDocument")).root.nodeId, selector: "#files" })).nodeId, files });
    // (the pitch analysis done too: its note track is part of the image, and a preview playing when it comes in is loaded again, at x 1)
    await until(`/^${N} stems/.test(document.getElementById("stem-status").textContent) && !/detecting/.test(document.getElementById("detect-status").textContent) && !/analyzing/.test(document.getElementById("nt-status").textContent)`, `the song of ${N} stems`, 60000);
    await mode("hot cues"); // (set once the song is in: set before, a page just loaded took its stored set after it, the default one, where the rocker is the chords')
    assert.equal(await js(PADS), "hot cues");
    await js(`(() => { window.__bar = []; new MutationObserver(() => window.__bar.push(document.getElementById("bar").textContent)).observe(document.getElementById("bar"), { childList: true, characterData: true, subtree: true }); })()`);
    await js(`import("/sp-1ll/preview.mjs").then((m) => m.seek(0, true))`);
    await js(`document.getElementById("play").click()`); await on("the preview, no speeds");
    assert.equal(await byte199(), 0);
    await reading(X1, "no speeds: the stems at x 1");
    await stop();
    // a key lit after that preview: the next one's image has the step
    await js(`document.getElementById("spd-k-1").click()`);
    await js(`import("/sp-1ll/preview.mjs").then((m) => m.seek(0, true))`);
    await js(`document.getElementById("play").click()`); await on("the preview with x 0.75 baked");
    assert.equal(await byte199(), 1 << 2, "the image packed for this preview carries the step");
    await atStep("tape-style");
    const tape = await sum();
    // pitch kept picked while it plays: packed again (the line says the stem on its way), and the step's tracks are other ones
    await js(`window.__bar.length = 0`);
    await pick("spd-pitch", "kept");
    await until(`${P}.then((m) => m.state().on && !m.state().busy && m.state().image[199] === 0x84)`, "packed again, pitch kept", 60000, `document.getElementById("bar").textContent`);
    assert.ok((await js(`window.__bar`)).some((t) => /^stretching (drums|bass|other|vocals) to x 0\.75, pitch kept: stem \d of [24], \d+ %…$/.test(t)), `the bar while it packed: ${JSON.stringify(await js(`window.__bar.slice(0, 8)`))}`);
    // (it was packed again while it played at the step: it is on at the step, with no key; after a seek too, which loads it again)
    // (reports of the song as loaded now are waited for: the last one of the song before says the step it was at)
    const fresh = async () => { const n = await js(`${P}.then((m) => m.state().since)`); await until(`${P}.then((m) => m.state().since >= ${n} + 3)`, "three reports of the song as loaded now", 10000); };
    await fresh();
    assert.equal(await js(`${P}.then((m) => m.state().stat.speed)`), -1, "the engine's step after the song was loaded again");
    await reading(AT, "pitch kept, packed again while it played at the step");
    await js(`import("/sp-1ll/preview.mjs").then((m) => m.seek(0))`); await fresh();
    assert.equal(await js(`${P}.then((m) => m.state().stat.speed)`), -1, "the engine's step after a seek");
    await reading(AT, "pitch kept, after a seek");
    assert.notEqual(await sum(), tape, "the step's first track is not the tape-style one");
    await stop();
    // stop while it packs (in the task of the play press, a new pack: another method): stopped, and the next play plays that song
    await pick("spd-method", "overlap-add");
    const off = await js(`(async () => { document.getElementById("play").click(); document.getElementById("stop").click(); const m = await import("/sp-1ll/preview.mjs"); return [m.state().on, m.state().busy, document.getElementById("bar").textContent, document.getElementById("play").getAttribute("aria-pressed")]; })()`);
    assert.deepEqual(off, [false, false, "stopped", "false"]);
    await sleep(1500);
    assert.deepEqual(await js(`${P}.then((m) => [m.state().on, m.state().busy, document.getElementById("bar").textContent])`), [false, false, "stopped"], "it stays stopped, and its pack writes nothing on the bar");
    await js(`import("/sp-1ll/preview.mjs").then((m) => m.seek(0, true))`);
    await js(`document.getElementById("play").click()`); await on("the next play");
    assert.equal(await byte199(), 0x84);
    await stop();
    await js(`document.getElementById("spd-k-1").click()`); await pick("spd-pitch", "tape"); await pick("spd-method", "vocoder");
    }
    await mode("");
  });
  await check("no console errors, no dialogs, all rendered text lowercase", async () => {
    assert.deepEqual(problems(), []);
    assert.deepEqual(await js(`window.__dialogs`), []);
    const caps = await js(`(() => { const out = []; const w = document.createTreeWalker(document.body, NodeFilter.SHOW_TEXT);
      for (let n; (n = w.nextNode());) { const el = n.parentElement;
        if (!el.checkVisibility() || el.closest("code, [data-case], input, textarea")) continue;
        const tt = getComputedStyle(el).textTransform; if (tt === "lowercase") continue;
        if (/[A-Z]/.test(n.textContent)) out.push(n.textContent.trim()); }
      for (const o of document.querySelectorAll("option, button")) if (/[A-Z]/.test(o.textContent) && getComputedStyle(o).textTransform !== "lowercase") out.push(o.textContent);
      return out; })()`);
    assert.deepEqual(caps, []);
  });
} finally {
  chrome.kill(); server.close(); dev.kill();
  try { fs.rmSync(tmp, { recursive: true, force: true, maxRetries: 10, retryDelay: 200 }); } catch (e) { console.log(`note: ${e.message}`); }
}
console.log(fail ? `FAIL (${fail})` : "PASS (24 checks)");
process.exit(fail ? 1 : 0);
