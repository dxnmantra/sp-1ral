// SPDX-License-Identifier: Apache-2.0
// Headless smoke test of the sp-1ll page (tools/web/sp-1ll/): it loads with no console errors, a
// 44.1 kHz click-track WAV picked through the file input is decoded, resampled to 48 kHz and run
// through detection in the worker (bpm within 1 %), the overrides move the values, the device tuning
// section shows every field and says why an edit would be refused, all rendered UI
// text is lowercase, no alert/confirm/prompt. Never opens a window: --headless=new, CDP over
// --remote-debugging-pipe. No chromium/chrome = skip (FAIL under CI=true).
//   node tools/web/test/sp-1ll-browser.mjs
import { spawn, execFileSync } from "node:child_process";
import fs from "node:fs";
import http from "node:http";
import os from "node:os";
import path from "node:path";
import assert from "node:assert/strict";
import { fileURLToPath } from "node:url";
import * as TUNE from "../sp-1ll/tune.mjs";

const WEB = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const has = (b) => { try { execFileSync("which", [b], { stdio: "ignore" }); return true; } catch { return false; } };
const BIN = ["chromium", "google-chrome-stable", "google-chrome", "chromium-browser"].find(has);
if (!BIN) {
  console.log("skip: no chromium or google-chrome on PATH (headless)");
  process.exit(process.env.CI === "true" ? 1 : 0);
}

const MIME = { ".html": "text/html", ".mjs": "text/javascript", ".js": "text/javascript", ".css": "text/css", ".json": "application/json",
  ".svg": "image/svg+xml", ".woff2": "font/woff2" };
const server = http.createServer((req, res) => {
  let f = path.join(WEB, decodeURIComponent(new URL(req.url, "http://x").pathname));
  if (fs.existsSync(f) && fs.statSync(f).isDirectory()) f = path.join(f, "index.html");
  if (req.method !== "GET" || !f.startsWith(WEB) || !fs.existsSync(f)) return res.writeHead(404).end();
  res.writeHead(200, { "content-type": MIME[path.extname(f)] || "application/octet-stream" });
  fs.createReadStream(f).pipe(res);
});
await new Promise((r) => server.listen(0, "127.0.0.1", r));

// 12 s click track, 44.1 kHz mono 16-bit, 117 bpm
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "sprl-sp1ll-b-"));
const SR = 44100, BPM = 117, n = SR * 12, pcm = Buffer.alloc(2 * n);
for (let t = 0.2; t < 11.9; t += 60 / BPM) {
  const s = Math.round(t * SR);
  for (let k = 0; k < 2000; k++) pcm.writeInt16LE(Math.round(16000 * Math.exp(-k / 280) * Math.sin(2 * Math.PI * 2500 * k / SR)), 2 * (s + k));
}
const hdr = Buffer.alloc(44);
hdr.write("RIFF", 0); hdr.writeUInt32LE(36 + pcm.length, 4); hdr.write("WAVEfmt ", 8); hdr.writeUInt32LE(16, 16);
hdr.writeUInt16LE(1, 20); hdr.writeUInt16LE(1, 22); hdr.writeUInt32LE(SR, 24); hdr.writeUInt32LE(2 * SR, 28);
hdr.writeUInt16LE(2, 32); hdr.writeUInt16LE(16, 34); hdr.write("data", 36); hdr.writeUInt32LE(pcm.length, 40);
const wav = path.join(tmp, "groove-drums.wav");
fs.writeFileSync(wav, Buffer.concat([hdr, pcm]));

const profile = path.join(tmp, "profile");
const chrome = spawn(BIN, ["--headless=new", "--remote-debugging-pipe", `--user-data-dir=${profile}`, "--no-first-run",
  "--no-default-browser-check", "--mute-audio", "--window-size=1400,1000", ...(process.env.CI ? ["--no-sandbox"] : []), "about:blank"],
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
const until = async (expr, what, ms = 20000) => {
  for (const t0 = Date.now(); Date.now() - t0 < ms; await sleep(50)) if (await js(expr)) return;
  throw new Error("timeout waiting for " + what);
};
const problems = () => events.flatMap((e) => {
  if (e.method === "Runtime.exceptionThrown") return [e.params.exceptionDetails.exception?.description || e.params.exceptionDetails.text];
  if (e.method === "Runtime.consoleAPICalled" && ["error", "warning", "assert"].includes(e.params.type)) return [e.params.args.map((a) => a.value ?? a.description).join(" ")];
  if (e.method === "Log.entryAdded" && e.params.entry.level === "error" && !/favicon\.ico$/.test(e.params.entry.url || ""))
    return [`${e.params.entry.text} ${e.params.entry.url || ""}`];
  return [];
});

let fail = 0;
const check = async (name, fn) => {
  try { await fn(); console.log(`ok   ${name}`); } catch (e) { fail++; console.log(`FAIL ${name}\n     ${String(e.message).split("\n").slice(0, 14).join("\n     ")}`); }
};
try {
  const { targetId } = await cdp("Target.createTarget", { url: "about:blank" }, undefined);
  session = (await cdp("Target.attachToTarget", { targetId, flatten: true }, undefined)).sessionId;
  for (const d of ["Page", "Runtime", "Log", "DOM"]) await cdp(`${d}.enable`);
  await cdp("Page.addScriptToEvaluateOnNewDocument", { source: `window.__dialogs = [];
    for (const k of ["alert", "confirm", "prompt"]) window[k] = () => { window.__dialogs.push(k); return null; };` });
  await cdp("Page.navigate", { url: `http://127.0.0.1:${server.address().port}/sp-1ll/` });
  await until(`document.readyState === "complete" && document.getElementById("key").options.length === 25`, "page ready");

  await check("loads: nav link, 24 keys + auto, upload disabled, connect offered", async () => {
    assert.equal(await js(`document.querySelector('nav.tabs [aria-current=page]').textContent`), "[sp-1ll]");
    assert.equal(await js(`document.getElementById("upload").disabled`), true);
    assert.equal(await js(`document.getElementById("connect").disabled`), false);
  });

  await check("a 44.1 kHz wav: decoded at 48 kHz, role from the name, detection in the worker within 1 %", async () => {
    const { root } = await cdp("DOM.getDocument");
    const { nodeId } = await cdp("DOM.querySelector", { nodeId: root.nodeId, selector: "#files" });
    await cdp("DOM.setFileInputFiles", { nodeId, files: [wav] });
    await js(`document.getElementById("files").dispatchEvent(new Event("change"))`);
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
    await js(`(() => { const s = document.getElementById("key"); s.value = String(9 | 0x80); s.dispatchEvent(new Event("change")); })()`);
    assert.equal(await js(`document.getElementById("key").selectedOptions[0].textContent`), "a minor");
    await js(`document.getElementById("match").click()`);
    assert.equal(await js(`document.getElementById("db-beat+").disabled`), true);
    assert.match(await js(`document.getElementById("up-status").textContent`), /connect the installer first/);
  });

  await check("device tuning: every field in every group, an insane edit says why, device buttons need a link", async () => {
    // counts from tune.mjs (sp-1ll.mjs pins them against sprl_tune.py): the page draws them all
    assert.equal(await js(`document.querySelectorAll("#tune-fields input[type=number]").length`), TUNE.N);
    assert.equal(await js(`document.querySelectorAll("#tune-fields section h3").length`), TUNE.GROUPS.length);
    assert.equal(await js(`document.getElementById("tune-led_1").value`), "0");
    for (const id of ["tune-read", "tune-write", "tune-reset"]) assert.equal(await js(`document.getElementById("${id}").disabled`), true);
    await js(`(() => { const i = document.getElementById("tune-led_2"); i.value = "0"; i.dispatchEvent(new Event("input")); })()`);
    assert.match(await js(`document.getElementById("tune-status").textContent`), /^can't write: led_1\.\.led_8/);
    assert.equal(await js(`document.getElementById("tune-status").classList.contains("error")`), true);
    await js(`(() => { const i = document.getElementById("tune-led_2"); i.value = "1"; i.dispatchEvent(new Event("input")); })()`);
    assert.equal(await js(`document.getElementById("tune-status").classList.contains("error")`), false);
  });

  await check("chords, note track, chains, presets, project tempo", async () => {
    await js(`(() => { const s = document.getElementById("chord-type"); s.value = "3"; s.dispatchEvent(new Event("change")); })()`);
    assert.match(await js(`document.getElementById("chord-cost").textContent`), /^140 cycles/);
    assert.ok(await js(`[...document.querySelectorAll("#chord-fields label")].some((l) => l.textContent === "source")`));
    await until(`/nothing to analyze/.test(document.getElementById("nt-status").textContent)`, "note track status"); // a drums stem only
    assert.equal(await js(`document.querySelectorAll("#chains > li").length`), 1);
    assert.equal(await js(`document.querySelector("#chains button").textContent`), "default");
    await js(`document.querySelector("#chains button").click()`);
    assert.equal(await js(`document.querySelectorAll("#chains select[aria-label$=type]").length`), 4);
    await js(`document.getElementById("node-on-0").click()`);
    assert.equal(await js(`document.querySelector("#chains button").textContent`), "filter > color > granular > space");
    await js(`(() => { const n = document.querySelector("#chains input[aria-label='preset name']"); n.value = "dark"; [...document.querySelectorAll("#chains button")].find((b) => b.textContent === "save as preset").click(); })()`);
    await until(`/saved "dark"/.test(document.getElementById("preset-status").textContent)`, "preset saved");
    assert.equal(await js(`document.querySelector("#presets li span").textContent`), "dark");
    assert.match(await js(`document.querySelector("#chains button").textContent`), /\(dark\)$/); // tagged: it is the preset's record
    // a built-in granular preset: its texture shows in the 4 per-grain selects, and they edit it
    await js(`(() => { const p = document.querySelector("#chains select[aria-label='preset to apply']"); p.value = "drone wall"; p.dispatchEvent(new Event("change"));
      [...document.querySelectorAll("#chains button")].find((b) => b.textContent === "apply to this stem").click(); })()`);
    assert.equal(await js(`document.querySelector("#chains button").textContent`), "granular > space (drone wall)");
    const tex = `(n) => document.getElementById([...document.querySelectorAll("#chains label")].find((l) => l.textContent === n).htmlFor)`;
    assert.deepEqual(await js(`["grain timing", "grain spread", "grain pitch", "reversed grains"].map((n) => (${tex})(n).value)`), ["3", "2", "0", "1"]);
    await js(`(() => { const s = (${tex})("reversed grains"); s.value = "3"; s.dispatchEvent(new Event("change")); })()`);
    assert.equal(await js(`(${tex})("reversed grains").value`), "3");
    assert.equal(await js(`document.querySelector("#chains button").textContent`), "granular > space"); // edited: no longer the preset's record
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

  await check("jams: the panel; making the pool and adding a jam need a link and a pool", async () => {
    assert.equal(await js(`document.getElementById("pool-create").disabled`), true);
    assert.equal(await js(`document.getElementById("jam-add").disabled`), true);
    assert.equal(await js(`document.querySelectorAll("#jams > li").length`), 0);
    assert.match(await js(`document.getElementById("jam-status").textContent`), /connect the installer/);
    // the jam editor opens from a jam's edit button only (tools/web/test/jam-edit.mjs drives its session)
    assert.equal(await js(`document.getElementById("jam-edit").hidden`), true);
    assert.equal(await js(`document.getElementById("je-grid").options.length`), 6);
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
  chrome.kill(); server.close();
  fs.rmSync(tmp, { recursive: true, force: true });
}
console.log(fail ? `FAIL (${fail})` : "PASS (6 checks)");
process.exit(fail ? 1 : 0);
