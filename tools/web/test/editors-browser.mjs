// SPDX-License-Identifier: Apache-2.0
// Headless browser tests of the mod editor pages (tools/web/editors/*.html): each page loads with
// no console errors, the core flow works through trusted mouse/keyboard input (Chrome DevTools
// protocol), the saved/exported files are what editors.mjs (the same code export.mjs runs) makes,
// refusals show their message and block export, all rendered UI text is lowercase, and no
// alert/confirm/prompt is used. The exports are then packed into a mod and checked by
// tools/sprl_mod.py, and the Lua files compiled and run against stubs if `luac`/`lua` exist.
// Never opens a window: --headless=new, CDP over --remote-debugging-pipe (no port, no WebSocket).
// No chromium/chrome = skip (FAIL under CI=true: the runner has google-chrome).
//   node tools/web/test/editors-browser.mjs
import { spawn, execFileSync } from "node:child_process";
import fs from "node:fs";
import http from "node:http";
import os from "node:os";
import path from "node:path";
import assert from "node:assert/strict";
import { fileURLToPath } from "node:url";
import * as ED from "../editors/editors.mjs";

const HERE = path.dirname(fileURLToPath(import.meta.url));
const WEB = path.resolve(HERE, "..");
const REPO = path.resolve(WEB, "../..");
const WS = path.dirname(REPO);
const PY = fs.existsSync(path.join(WS, ".venv/bin/python")) ? path.join(WS, ".venv/bin/python") : "python3";
const GOLD = path.join(HERE, "editors");
const has = (b) => { try { execFileSync("which", [b], { stdio: "ignore" }); return true; } catch { return false; } };
const BIN = ["chromium", "google-chrome-stable", "google-chrome", "chromium-browser"].find(has);
if (!BIN) {
  console.log("skip: no chromium or google-chrome on PATH (the editor browser tests need one, headless)");
  process.exit(process.env.CI === "true" ? 1 : 0);
}

// ---- static server for tools/web ------------------------------------------------------------------
const MIME = { ".html": "text/html", ".mjs": "text/javascript", ".js": "text/javascript", ".css": "text/css", ".json": "application/json",
  ".webm": "video/webm", ".webp": "image/webp", ".svg": "image/svg+xml", ".woff2": "font/woff2", ".png": "image/png" };
const server = http.createServer((req, res) => {
  const f = path.join(WEB, decodeURIComponent(new URL(req.url, "http://x").pathname));
  if (req.method !== "GET" || !f.startsWith(WEB) || !fs.existsSync(f) || fs.statSync(f).isDirectory()) return res.writeHead(404).end();
  res.writeHead(200, { "content-type": MIME[path.extname(f)] || "application/octet-stream" });
  fs.createReadStream(f).pipe(res);
});
await new Promise((r) => server.listen(0, "127.0.0.1", r));
const BASE = `http://127.0.0.1:${server.address().port}/editors/`;

// ---- headless chromium, CDP over fds 3/4 ------------------------------------------------------------
const profile = fs.mkdtempSync(path.join(os.tmpdir(), "sprl-editors-"));
const chrome = spawn(BIN, ["--headless=new", "--remote-debugging-pipe", `--user-data-dir=${profile}`, "--no-first-run",
  "--no-default-browser-check", "--mute-audio", "--window-size=1400,1000", ...(process.env.CI ? ["--no-sandbox"] : []), "about:blank"],
{ stdio: ["ignore", "ignore", "ignore", "pipe", "pipe"] });
const [, , , toChrome, fromChrome] = chrome.stdio;
const pending = new Map(), events = [];
let seq = 0, buf = "";
fromChrome.setEncoding("utf8");
fromChrome.on("data", (d) => {
  buf += d;
  for (let i; (i = buf.indexOf("\0")) >= 0; buf = buf.slice(i + 1)) {
    const m = JSON.parse(buf.slice(0, i));
    if (m.id) { pending.get(m.id)?.(m); pending.delete(m.id); } else events.push(m);
  }
});
let session;
const cdp = (method, params = {}, sessionId = session) => new Promise((res, rej) => {
  pending.set(++seq, (m) => (m.error ? rej(new Error(`${method}: ${m.error.message}`)) : res(m.result)));
  toChrome.write(JSON.stringify({ id: seq, method, params, sessionId }) + "\0");
});
const quit = () => { chrome.kill(); server.close(); // chrome may still be writing its profile as it dies: a leftover temp dir is not a test failure
  try { fs.rmSync(profile, { recursive: true, force: true, maxRetries: 10, retryDelay: 200 }); } catch (e) { console.log(`note: ${e.message}`); }
};
const { targetId } = await cdp("Target.createTarget", { url: "about:blank" }, undefined);
session = (await cdp("Target.attachToTarget", { targetId, flatten: true }, undefined)).sessionId;
for (const d of ["Page", "Runtime", "Log", "DOM"]) await cdp(`${d}.enable`);
// in every page, before its scripts: record downloads (download() clicks an <a download>) and dialogs
await cdp("Page.addScriptToEvaluateOnNewDocument", { source: `
  window.__dl = []; window.__dialogs = [];
  for (const k of ["alert", "confirm", "prompt"]) window[k] = (...a) => { window.__dialogs.push(k); return null; };
  const click = HTMLAnchorElement.prototype.click;
  HTMLAnchorElement.prototype.click = function () {
    if (!this.download) return click.call(this);
    const name = this.download;
    window.__dl.push(fetch(this.href).then((r) => r.text()).then((text) => ({ name, text })));
  };` });

async function js(fn, ...args) {
  const r = await cdp("Runtime.evaluate", { expression: `(${fn})(...${JSON.stringify(args)})`, awaitPromise: true, returnByValue: true });
  if (r.exceptionDetails) throw new Error(r.exceptionDetails.exception?.description || JSON.stringify(r.exceptionDetails));
  return r.result.value;
}
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
async function until(fn, what, ms = 5000) {
  for (const t0 = Date.now(); Date.now() - t0 < ms; await sleep(30)) if (await js(fn)) return;
  throw new Error("timeout waiting for " + what);
}
/** Problems the page logged since `from` (console errors/warnings, exceptions, non-network log errors). */
const problems = (from) => events.slice(from).flatMap((e) => {
  if (e.method === "Runtime.exceptionThrown") return [e.params.exceptionDetails.exception?.description || e.params.exceptionDetails.text];
  if (e.method === "Runtime.consoleAPICalled" && ["error", "warning", "assert"].includes(e.params.type))
    return [e.params.args.map((a) => a.value ?? a.description).join(" ")];
  // network: the static server has no /events or /input, so the sim link is offline (by design)
  if (e.method === "Log.entryAdded" && e.params.entry.level === "error" && e.params.entry.source !== "network") return [e.params.entry.text];
  return [];
});
let mark = 0;
async function open(page, ready) {
  mark = events.length;
  await cdp("Page.navigate", { url: BASE + page });
  await until(`() => document.readyState === "complete" && (${ready})()`, page + " ready");
}

// trusted input at the element's center; refuses an element something else covers
async function click(sel, i = 0) {
  const at = await js((sel, i) => {
    const el = document.querySelectorAll(sel)[i];
    if (!el) return `no ${sel}[${i}]`;
    el.scrollIntoView({ block: "center" });
    const r = el.getBoundingClientRect(), x = r.left + r.width / 2, y = r.top + r.height / 2;
    const hit = document.elementFromPoint(x, y);
    return hit === el || el.contains(hit) || hit?.control === el ? [x, y] : `${sel}[${i}] is covered by ${hit?.outerHTML.slice(0, 80)}`;
  }, sel, i);
  if (typeof at === "string") throw new Error(at);
  for (const type of ["mousePressed", "mouseReleased"])
    await cdp("Input.dispatchMouseEvent", { type, x: at[0], y: at[1], button: "left", clickCount: 1 });
}
/** Type into a field (replacing its value) and leave it, as a user does: input + change events. */
async function type(sel, text, i = 0, tries = 3) {
  await click(sel, i);
  await cdp("Input.dispatchKeyEvent", { type: "rawKeyDown", modifiers: 2, key: "a", code: "KeyA", windowsVirtualKeyCode: 65, commands: ["selectAll"] });
  await cdp("Input.dispatchKeyEvent", { type: "keyUp", modifiers: 2, key: "a", code: "KeyA", windowsVirtualKeyCode: 65 });
  await cdp("Input.insertText", { text: String(text) });
  // a slow runner can land the click before the field takes focus: then the text went nowhere
  if (await js((sel, i, t) => document.querySelectorAll(sel)[i].value !== t, sel, i, String(text)) && tries > 1) return type(sel, text, i, tries - 1);
  await js((sel, i) => document.querySelectorAll(sel)[i].blur(), sel, i);
}
const choose = (sel, value, i = 0) => js((sel, value, i) => {
  const s = document.querySelectorAll(sel)[i];
  s.value = value;
  s.dispatchEvent(new Event("change", { bubbles: true }));
}, sel, value, i);
async function openFile(sel, file) {
  const { result } = await cdp("Runtime.evaluate", { expression: `document.querySelector(${JSON.stringify(sel)})` });
  await cdp("DOM.setFileInputFiles", { files: [file], objectId: result.objectId });
}
const text = (sel) => js((sel) => document.querySelector(sel).textContent, sel);
const errs = () => js(() => { const e = document.getElementById("errs"); return { cls: e.className, text: e.textContent }; });
/** Downloads so far on this page: [{name, text}]. */
const downloads = () => js(() => Promise.all(window.__dl));
/** Rendered text with capitals outside code/paths/inputs (the theme's keep-case set). */
const capitals = () => js(() => {
  const bad = [], w = document.createTreeWalker(document.body, NodeFilter.SHOW_TEXT);
  for (let n; (n = w.nextNode());) {
    const p = n.parentElement, t = n.data.trim();
    if (!/[A-Z]/.test(t) || p.closest("code, kbd, samp, pre, input, textarea, [data-case], script, style, svg title")) continue;
    if (!p.checkVisibility() || getComputedStyle(p).textTransform === "lowercase") continue;
    bad.push(t.slice(0, 60));
  }
  for (const el of document.querySelectorAll("[placeholder], input[type=button], input[type=submit]"))
    if (/[A-Z]/.test(el.placeholder || el.value) && getComputedStyle(el).textTransform !== "lowercase") bad.push(el.outerHTML.slice(0, 60));
  return bad;
});
/** Checks every page gets after its flow. */
async function pageChecks() {
  assert.deepEqual(await capitals(), [], "rendered text with capitals");
  assert.deepEqual(await js(() => window.__dialogs), [], "alert/confirm/prompt used");
  assert.deepEqual(problems(mark), [], "console errors");
}

const tests = [];
const test = (name, fn) => tests.push([name, fn]);
const out = {}; // exported files, for the round trip
const TMP = fs.mkdtempSync(path.join(os.tmpdir(), "sprl-editors-mod-"));

test("index: loads, links to the three editors", async () => {
  await open("index.html", () => document.querySelector("#guides"));
  const links = await js(() => [...document.querySelectorAll("main li > a[href$='.html']")].map((a) => a.getAttribute("href")));
  assert.deepEqual(links, ["led.html", "input.html", "manifest.html"]);
  await pageChecks();
});

test("led designer: click LEDs, frame ms, add frame, loop -> save design + export leds.lua", async () => {
  await open("led.html", () => document.querySelectorAll("#face circle").length === 8 && document.querySelector("#frames tr"));
  for (let n = 0; n < 3; n++) await click("#face circle", 0); // 0 -> 0.25 -> 0.5 -> 1
  await click("#face circle", 7);
  await type("#ms", 120);
  await click("#add"); // copies the selected frame after it and selects the copy
  for (let n = 0; n < 2; n++) await click("#face circle", 1);
  await type("#ms", 300);
  await type("#duties input", 0.7, 2);
  await click("#loop");
  const want = { loop: false, frames: [{ ms: 120, duty: [1, 0, 0, 0, 0, 0, 0, 0.25] }, { ms: 300, duty: [1, 0.5, 0.7, 0, 0, 0, 0, 0.25] }] };
  assert.equal(await js(() => document.querySelectorAll("#frames tr").length), 2);
  assert.equal(await js(() => document.querySelector("#frames tr.sel td").textContent), "2");
  assert.deepEqual(await js(() => [...document.querySelectorAll("#face circle")].map((c) => +c.getAttribute("fill-opacity") !== PREVIEW.ledOpacity(0))),
    [true, true, true, false, false, false, false, true]);
  assert.deepEqual(await errs(), { cls: "good", text: "ok" });
  await click("#play");
  await sleep(100);
  await click("#stop");
  await click("#save");
  await click("#export");
  const [save, exp] = await downloads();
  assert.equal(save.name, "led-design.json");
  assert.equal(save.text, JSON.stringify(want, null, 2) + "\n");
  assert.deepEqual(ED.ledCheck(JSON.parse(save.text)), []);
  assert.equal(exp.name, "leds.lua");
  assert.equal(exp.text, ED.ledExport(want));
  out["leds.lua"] = exp.text;
  // a bad frame time is refused with its message and blocks export
  await type("#ms", 15);
  assert.equal((await errs()).cls, "bad");
  assert.match((await errs()).text, /frame 2: ms must be 10\.\.60000 in steps of 10/);
  await click("#export");
  assert.equal((await downloads()).length, 2, "export of a bad design downloaded a file");
  // open a saved design (the golden fixture)
  await openFile("#open", path.join(GOLD, "led-design.json"));
  await until(() => document.getElementById("errs").textContent === "ok", "design opened");
  const gold = JSON.parse(fs.readFileSync(path.join(GOLD, "led-design.json"), "utf8"));
  assert.equal(await js(() => document.querySelectorAll("#frames tr").length), gold.frames.length);
  await click("#save");
  assert.deepEqual(JSON.parse((await downloads())[2].text), gold);
  await pageChecks();
});

test("input mapper: add mappings; Track 1+4, Function > 2.5 s, Play+Track refused with the message", async () => {
  await open("input.html", () => document.getElementById("errs").textContent === "ok");
  const box = (key, row = 0) => click(`#keys tr:nth-child(${row + 1}) input[type=checkbox]`, ED.KEYS.indexOf(key));
  const refused = async (re) => {
    const e = await errs();
    assert.equal(e.cls, "bad", e.text);
    assert.match(e.text, re);
    const n = (await downloads()).length;
    await click("#export");
    assert.equal((await downloads()).length, n, "a refused map was exported");
  };
  await click("#addkey");
  assert.deepEqual(await js(() => [...document.querySelectorAll("#keys tr input[type=checkbox]")].map((c) => c.checked)),
    [false, true, false, false, false, false]); // the new mapping: track_2
  await box("track_1");
  await box("track_4");
  await refused(/key mapping 1: track 1 \+ track 4 is the safety kit's exit gesture and cannot be mapped/);
  await box("track_1");
  await box("track_4");
  assert.equal((await errs()).cls, "good");
  await box("play");
  await refused(/key mapping 1: play and the track keys share one resistor ladder/);
  await box("track_2");
  await box("play");
  await box("fn");
  await choose("#keys select", "long");
  await type("#keys input[type=number]", 3000);
  await refused(/key mapping 1: function held 3 s powers off; a function long press may be at most 2500 ms/);
  await type("#keys input[type=number]", 2500);
  assert.equal((await errs()).cls, "good");
  await type("#keys input[type=text]", "on_fn");
  await type("#keys input[type=text]", "end");
  await refused(/action must be a lua name/);
  await type("#keys input[type=text]", "on_fn");
  // a Track 1 alone mapping exports, with a note; then removed with its − button
  await click("#addkey");
  await box("track_2", 1);
  await box("track_1", 1);
  assert.match((await errs()).text, /^ok\nnote: key mapping 2: track 1 alone also fires/);
  await click("#keys tr:nth-child(2) button", 1);
  assert.equal(await js(() => document.querySelectorAll("#keys tr").length), 1);
  await click("#addfader");
  await type("#faders input[type=number]", 0.25, 1);
  assert.equal(await text("#perms"), "input, fader");
  const want = { keys: [{ keys: ["fn"], on: "long", ms: 2500, action: "on_fn" }], faders: [{ fader: 1, lo: 0.25, hi: 1, action: "fader_high" }] };
  await click("#save");
  await click("#export");
  const [save, exp] = await downloads();
  assert.equal(save.name, "input-map.json");
  assert.deepEqual(JSON.parse(save.text), want);
  assert.equal(exp.name, "inputs.lua");
  assert.equal(exp.text, ED.inputExport(want));
  out["inputs.lua"] = exp.text;
  // the map survives a reload (localStorage) and the golden map opens
  await open("input.html", () => document.querySelectorAll("#keys tr").length === 1);
  await openFile("#open", path.join(GOLD, "input-map.json"));
  const gold = JSON.parse(fs.readFileSync(path.join(GOLD, "input-map.json"), "utf8"));
  await until(`() => document.querySelectorAll("#keys tr").length === ${gold.keys.length}`, "map opened");
  await click("#export");
  assert.equal((await downloads())[0].text, fs.readFileSync(path.join(GOLD, "inputs.lua"), "utf8"));
  await pageChecks();
});

test("manifest editor: fields, permissions, icon LEDs -> manifest.json", async () => {
  await open("manifest.html", () => document.querySelectorAll("#face circle").length === 8 && document.getElementById("errs").textContent === "ok");
  await type("#name", "blink-test");
  await type("#version", "0.2");
  await type("#author", "A. Tester");
  await click("#perms input", 1); // input
  await click("#perms input", 2); // fader
  await click("#face circle", 0); // bit 0 off (the default icon is 1)
  await click("#face circle", 4);
  await click("#face circle", 7);
  assert.equal(await text("#icon"), "144 (0b10010000)");
  const want = { name: "blink-test", version: "0.2", author: "A. Tester", api: 1, icon: 144, permissions: ["led", "input", "fader"] };
  await click("#export");
  const [exp] = await downloads();
  assert.equal(exp.name, "manifest.json");
  assert.equal(exp.text, ED.manifestExport(want));
  out["manifest.json"] = exp.text;
  await type("#name", "x".repeat(32));
  assert.match((await errs()).text, /name: 1\.\.31 utf-8 bytes/);
  await click("#export");
  assert.equal((await downloads()).length, 1, "a bad manifest was exported");
  await openFile("#open", path.join(GOLD, "manifest.json"));
  const gold = JSON.parse(fs.readFileSync(path.join(GOLD, "manifest.json"), "utf8"));
  await until(`() => document.getElementById("name").value === ${JSON.stringify(gold.name)}`, "manifest opened");
  assert.deepEqual(await js(() => [...document.querySelectorAll("#perms input")].map((c) => c.checked)),
    ED.PERMS.map((p) => gold.permissions.includes(p)));
  await pageChecks();
});

test("round trip: the exported files pack into a mod sprl_mod.py accepts; the Lua compiles and runs", () => {
  const dir = path.join(TMP, "mod");
  fs.mkdirSync(dir);
  for (const [f, t] of Object.entries(out)) fs.writeFileSync(path.join(dir, f), t);
  fs.writeFileSync(path.join(dir, "main.lua"), `local anim = assert(load(files["leds.lua"]))()
anim.play()
assert(load(files["inputs.lua"]))()({on_fn = function() anim.stop() end, fader_high = function(v) faded = v end})
`);
  const mod = path.join(TMP, "blink-test.sprlmod");
  const tool = path.join(REPO, "tools/sprl_mod.py");
  execFileSync(PY, [tool, "pack", dir, "-o", mod], { stdio: "pipe" });
  const checked = execFileSync(PY, [tool, "check", mod], { encoding: "utf8" });
  assert.match(checked, /blink-test/);
  if (!has("luac") || !has("lua")) return console.log("     (no luac/lua on PATH: Lua compile/run skipped)");
  for (const f of ["leds.lua", "inputs.lua", "main.lua"]) execFileSync("luac", ["-p", path.join(dir, f)], { stdio: "pipe" });
  // run main.lua against stubs of the mod API it uses; tick the timers past the LED design and a long Function press
  const run = path.join(TMP, "run.lua");
  fs.writeFileSync(run, `local dir = ...
files, ticks, keys, leds = {}, {}, {}, {}
for _, f in ipairs{"leds.lua", "inputs.lua"} do local h = assert(io.open(dir .. "/" .. f)); files[f] = h:read("a"); h:close() end
led = {set = function(k, v) assert(k >= 1 and k <= 8 and v >= 0 and v <= 1); leds[k] = v end}
local n = 0
timer = {every = function(ms, f) n = n + 1; ticks[n] = f; return n end, cancel = function(id) ticks[id] = nil end}
input = {on = function(k, f) keys[k] = f end}
fader = {get = function() return 0.5 end}
dofile(dir .. "/main.lua")
local function run(ms) for _ = 1, ms // 10 do for _, f in pairs(ticks) do f() end end end
run(1000)
assert(keys.fn, "inputs.lua did not bind fn")
keys.fn(true); run(2600); keys.fn(false)
print(faded, leds[8])
`);
  const r = execFileSync("lua", [run, dir], { encoding: "utf8" }).trim();
  assert.equal(r, "0.5\t0.25"); // the fader action ran; the design's last frame left LED 8 at 0.25
});

let failed = 0;
try {
  for (const [name, fn] of tests) {
    try {
      await fn();
      console.log(`ok   ${name}`);
    } catch (e) {
      failed++;
      console.log(`FAIL ${name}\n${e.stack}`);
    }
  }
} finally {
  quit();
  fs.rmSync(TMP, { recursive: true, force: true });
}
console.log(`${tests.length - failed}/${tests.length} passed (${BIN} --headless=new)`);
process.exit(failed ? 1 : 0);
