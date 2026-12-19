// SPDX-License-Identifier: Apache-2.0
// Headless check of the close-up flights on the real preview page (needs chromium and assets/render):
// drives home -> Play, back, Play -> Fader 1, back mid-flight and Fader 2 mid-flight, samples the
// rendered picture every animation frame and asserts no jump where one clip hands over to the next:
// the mean abs pixel diff at each switch stays under 1.5x the per-frame motion around it.
// Never opens a window (--headless=new). Optional: --capture out.webp records Play in and back
// (60 fps animated webp, 360 px wide; needs ffmpeg).
// Run: node tools/web/test/flight-browser.mjs [--capture out.webp]
import { spawn, execFileSync } from "node:child_process";
import fs from "node:fs";
import http from "node:http";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const WEB = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const CAPTURE = process.argv.includes("--capture") ? process.argv[process.argv.indexOf("--capture") + 1] : null;
const BIN = ["chromium", "google-chrome-stable", "google-chrome"].find((b) => {
  try { execFileSync("which", [b], { stdio: "ignore" }); return true; } catch { return false; }
});
if (!BIN || !fs.existsSync(path.join(WEB, "assets/render/manifest.json"))) {
  console.log("skip: no chromium or no assets/render");
  process.exit(0);
}

// ---- static server for tools/web ------------------------------------------------------------------
const MIME = { ".html": "text/html", ".mjs": "text/javascript", ".js": "text/javascript", ".css": "text/css", ".json": "application/json",
  ".webm": "video/webm", ".webp": "image/webp", ".svg": "image/svg+xml", ".woff2": "font/woff2", ".png": "image/png" };
const server = http.createServer((req, res) => {
  const f = path.join(WEB, decodeURIComponent(new URL(req.url, "http://x").pathname));
  if (!f.startsWith(WEB) || !fs.existsSync(f) || fs.statSync(f).isDirectory()) return res.writeHead(404).end();
  res.writeHead(200, { "content-type": MIME[path.extname(f)] || "application/octet-stream" });
  fs.createReadStream(f).pipe(res);
});
await new Promise((r) => server.listen(0, "127.0.0.1", r));
const URL0 = `http://127.0.0.1:${server.address().port}/preview/index.html?potato=off`;

// ---- headless chromium on the GPU, over the DevTools protocol ---------------------------------------
const profile = fs.mkdtempSync(path.join(os.tmpdir(), "flight-"));
const chrome = spawn(BIN, ["--headless=new", "--ignore-gpu-blocklist", "--enable-gpu", "--use-angle=vulkan",
  "--remote-debugging-port=0", `--user-data-dir=${profile}`, "--autoplay-policy=no-user-gesture-required", "--mute-audio",
  "--no-first-run", "--window-size=1000,1200", URL0], { stdio: ["ignore", "ignore", "pipe"] });
const quit = () => { chrome.kill(); server.close(); // chrome may still be writing its profile as it dies: a leftover temp dir is not a test failure
  try { fs.rmSync(profile, { recursive: true, force: true, maxRetries: 10, retryDelay: 200 }); } catch (e) { console.log(`note: ${e.message}`); }
};
const port = await new Promise((res, rej) => {
  let buf = "";
  chrome.stderr.on("data", (d) => { buf += d; const m = /DevTools listening on ws:\/\/[^:]+:(\d+)/.exec(buf); if (m) res(m[1]); });
  chrome.on("exit", () => rej(new Error("chromium exited:\n" + buf)));
});
let page;
for (let i = 0; i < 50 && !page; i++) {
  page = (await (await fetch(`http://127.0.0.1:${port}/json/list`)).json()).find((t) => t.type === "page" && t.url.includes("/preview/"));
  if (!page) await new Promise((r) => setTimeout(r, 100));
}
const ws = new WebSocket(page.webSocketDebuggerUrl);
await new Promise((r) => (ws.onopen = r));
let seq = 0;
const pending = new Map();
ws.onmessage = (e) => { const m = JSON.parse(e.data); pending.get(m.id)?.(m); pending.delete(m.id); };
const cdp = (method, params = {}) => new Promise((r) => { pending.set(++seq, r); ws.send(JSON.stringify({ id: seq, method, params })); });
async function js(fn, ...args) {
  const r = await cdp("Runtime.evaluate", { expression: `(${fn})(...${JSON.stringify(args)})`, awaitPromise: true, returnByValue: true });
  if (r.error) throw new Error(r.error.message);
  if (r.result.exceptionDetails) throw new Error(r.result.exceptionDetails.exception?.description || JSON.stringify(r.result.exceptionDetails));
  return r.result.result.value;
}

// ---- in the page: sampler + driver ----------------------------------------------------------------
function setup() {
  return new Promise((res, rej) => {
    const t0 = performance.now();
    (function wait() {
      const el = document.querySelector(".devwrap.render");
      if (el && el.querySelector(".hits [aria-label^='Play']")) return res(go(el));
      if (performance.now() - t0 > 10000) return rej(new Error("no rendered device on the preview page"));
      setTimeout(wait, 50);
    })();
  });
  function go(el) {
    const cv = document.createElement("canvas"), cx = cv.getContext("2d", { willReadFrequently: true });
    let prev = null, on = false, log = [], pngs = null, note = null, t0 = null;
    const vids = () => [...el.querySelectorAll("video")];
    const layers = () => [...el.children].filter((e) => (e.tagName === "IMG" || e.tagName === "VIDEO") && getComputedStyle(e).opacity !== "0");
    function grab() {
      cx.fillStyle = "#808080";
      cx.fillRect(0, 0, cv.width, cv.height);
      const ls = layers();
      for (const l of ls) cx.drawImage(l, 0, 0, cv.width, cv.height);
      const d = cx.getImageData(0, 0, cv.width, cv.height).data;
      let diff = 0;
      if (prev) { for (let i = 0; i < d.length; i += 4) diff += Math.abs(d[i] - prev[i]) + Math.abs(d[i + 1] - prev[i + 1]) + Math.abs(d[i + 2] - prev[i + 2]); diff /= (d.length / 4) * 3; }
      prev = d;
      const top = ls[ls.length - 1];
      const key = !top ? "none" : top.tagName === "IMG" ? "img:" + top.src.split("/").pop() : `vid${vids().indexOf(top)}:${top.dataset.src}`;
      log.push({ diff, key, note });
      note = null;
      // the capture is 60 fps whatever rate animation frames come at: one picture per 1/60 s slot
      const now = performance.now();
      t0 ??= now;
      if (pngs) while (pngs.length <= ((now - t0) * 60) / 1000) pngs.push(cv.toDataURL("image/png"));
    }
    const loop = () => { if (on) { grab(); requestAnimationFrame(loop); } };
    const rest = () => !vids().some((v) => v.style.opacity === "1");
    const backHidden = () => el.querySelector(".back").hidden;
    const until = (f, ms = 6000) => new Promise((res, rej) => {
      const t0 = performance.now();
      (function p() { if (f()) res(); else if (performance.now() - t0 > ms) rej(new Error("timeout waiting for " + f)); else requestAnimationFrame(p); })();
    });
    const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
    const act = {
      play: () => el.querySelector(".hits [aria-label^='Play']").dispatchEvent(new PointerEvent("pointerdown", { shiftKey: true, bubbles: true })),
      fader: (i) => { const r = document.querySelectorAll("#faders input")[i - 1]; r.value = 0.5; r.dispatchEvent(new Event("input")); },
      back: () => el.querySelector(".back").click(),
    };
    const flying = () => until(() => !rest());
    const close = () => until(() => rest() && !backHidden());
    const home = () => until(() => rest() && backHidden());
    window.__flight = {
      async run(steps, width, capture) {
        cv.width = width;
        cv.height = Math.round((width * el.clientHeight) / el.clientWidth);
        prev = null; log = []; pngs = capture ? [] : null; on = true; t0 = null;
        requestAnimationFrame(loop);
        await sleep(100); // a few samples of the start state first
        for (const [what, arg, label] of steps) {
          if (what === "sleep") { await sleep(arg); continue; }
          if (what === "until") { await ({ flying, close, home })[arg](); continue; }
          note = label;
          act[what](arg);
        }
        await sleep(150);
        on = false;
        return { log, pngs, failed: sessionStorage.getItem("sprl.potato.failed") };
      },
    };
    return true;
  }
}

// ---- the runs -----------------------------------------------------------------------------------------
const RUNS = {
  "1 home -> Play": [["play", null, "select play"], ["until", "flying"], ["until", "close"]],
  "2 close Play -> back": [["back", null, "back"], ["until", "flying"], ["until", "home"]],
  "3 close Play -> Fader 1": [["play", null, "select play"], ["until", "flying"], ["until", "close"], ["sleep", 200],
    ["fader", 1, "select fader_1"], ["until", "flying"], ["until", "close"], ["back", null, "back"], ["until", "flying"], ["until", "home"]],
  "5 flying in -> back": [["play", null, "select play"], ["until", "flying"], ["sleep", 450], ["back", null, "back mid-flight"], ["until", "home"]],
  "6 flying in -> Fader 2": [["play", null, "select play"], ["until", "flying"], ["sleep", 500], ["fader", 2, "select fader_2 mid-flight"],
    ["until", "close"], ["back", null, "back"], ["until", "flying"], ["until", "home"]],
};

const median = (a) => { const s = [...a].sort((x, y) => x - y); return s.length ? s[s.length >> 1] : 0; };
let bad = 0;
const rows = [];
try {
  for (let i = 0; ; i++) { // the page may still be navigating when we attach
    try { await js(setup); break; } catch (e) { if (i > 20 || !/context/i.test(e.message)) throw e; await new Promise((r) => setTimeout(r, 250)); }
  }
  await new Promise((r) => setTimeout(r, 500)); // fonts, first decode
  const allMotion = [];
  const results = {};
  for (const [name, steps] of Object.entries(RUNS)) {
    const { log, failed } = await js((s) => window.__flight.run(s, 120, false), steps);
    if (failed) throw new Error(`a clip stalled or failed (${name}): the page fell back to posters`);
    results[name] = log;
    for (let i = 1; i < log.length; i++) if (log[i].key === log[i - 1].key && log[i].key.startsWith("vid") && log[i].diff > 0) allMotion.push(log[i].diff);
  }
  const normal = median(allMotion);
  console.log(`normal per-frame motion (median nonzero diff while a clip plays): ${normal.toFixed(2)} / 255`);
  for (const [name, log] of Object.entries(results)) {
    for (let i = 1; i < log.length; i++) {
      if (log[i].key === log[i - 1].key) continue;
      // normal per-frame motion at this point of the flight: the clip frames on either side of the
      // switch (the flight eases, so the run-wide median undersells mid-flight motion); never below it
      const near = [];
      for (let j = Math.max(1, i - 6); j < Math.min(log.length, i + 7); j++) {
        if (j !== i && log[j].key === log[j - 1].key && log[j].key.startsWith("vid") && log[j].diff > 0) near.push(log[j].diff);
      }
      const local = near.length ? median(near) : normal, limit = 1.5 * Math.max(local, normal);
      const kind = (k) => (k.startsWith("vid") ? "clip" : k.replace(/^img:/, ""));
      const what = `${kind(log[i - 1].key)} -> ${kind(log[i].key)}`;
      const ok = log[i].diff <= limit;
      if (!ok) bad++;
      rows.push(`${ok ? "ok  " : "JUMP"} ${name.padEnd(24)} ${what.padEnd(30)} diff ${log[i].diff.toFixed(2).padStart(6)}  local ${local.toFixed(2).padStart(6)}  limit ${limit.toFixed(2).padStart(6)}`);
    }
  }
  console.log(rows.join("\n"));
  if (CAPTURE) {
    const steps = [["play", null, "select play"], ["until", "flying"], ["until", "close"], ["sleep", 250], ["back", null, "back"], ["until", "flying"], ["until", "home"]];
    const { pngs } = await js((s) => window.__flight.run(s, 360, true), steps);
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), "flight-cap-"));
    pngs.forEach((u, i) => fs.writeFileSync(path.join(dir, `f${String(i).padStart(4, "0")}.png`), Buffer.from(u.split(",")[1], "base64")));
    fs.mkdirSync(path.dirname(path.resolve(CAPTURE)), { recursive: true });
    execFileSync("ffmpeg", ["-y", "-loglevel", "error", "-framerate", "60", "-i", path.join(dir, "f%04d.png"), "-c:v", "libwebp_anim", "-loop", "0", "-quality", "80", CAPTURE]);
    fs.rmSync(dir, { recursive: true, force: true });
    console.log(`capture: ${CAPTURE} (${pngs.length} frames at 60 fps)`);
  }
} finally {
  quit();
}
console.log(bad ? `FAIL: ${bad} switch point(s) jump` : `${rows.length} switch points, no jump`);
process.exit(bad ? 1 : 0);
