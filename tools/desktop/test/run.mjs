// SPDX-License-Identifier: Apache-2.0
// Tests for tools/desktop/lib.js. Node built-ins only: no electron, no window, no pkexec.
//   node tools/desktop/test/run.mjs
import { createRequire } from "node:module";
import { EventEmitter } from "node:events";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import assert from "node:assert/strict";

const require = createRequire(import.meta.url);
const L = require("../lib.js");
const REPO = path.resolve(L.WEB, "../..");

const tests = [];
const test = (name, fn) => tests.push([name, fn]);
const W = (p) => path.join(L.WEB, p);

test("SERVED == tools/sprl_sim.py SERVED", () => {
  const py = fs.readFileSync(path.join(REPO, "tools/sprl_sim.py"), "utf8").match(/^SERVED = \(([^)]*)\)/m)[1];
  assert.deepEqual(L.SERVED, [...py.matchAll(/"([^"]+)"/g)].map((m) => m[1]));
  const pyf = fs.readFileSync(path.join(REPO, "tools/sprl_sim.py"), "utf8").match(/^SERVED_FILES = \(([^)]*)\)/m)[1];
  assert.deepEqual(L.SERVED_FILES, [...pyf.matchAll(/"([^"]+)"/g)].map((m) => m[1]));
});

test("protocol: path mapping", () => {
  const ok = {
    "app://sprl/": "preview/index.html",
    "app://sprl/index.html": "preview/index.html",
    "app://sprl/device/": "device/index.html",
    "app://sprl/device/flash.mjs": "device/flash.mjs",
    "app://sprl/device/page.mjs?x=1#y": "device/page.mjs",
    "app://sprl/editors/led.html": "editors/led.html",
    "app://sprl/catalog/catalog.json": "catalog/catalog.json",
    "app://sprl/preview/preview.js": "preview/preview.js",
    "app://sprl/editors/%6Ced.html": "editors/led.html",
    "app://sprl/assets/theme.css": "assets/theme.css",
    "app://sprl/assets/render/clips/play.webm": "assets/render/clips/play.webm",
    "app://sprl/sprl.js": "sprl.js",
    "app://sprl/device/../sprl.js": "sprl.js", // the device page's ../sprl.js
    "app://sprl/assets/fonts/Inter-Regular-latin.woff2": "assets/fonts/Inter-Regular-latin.woff2",
  };
  for (const [u, f] of Object.entries(ok)) assert.equal(L.resolve(u), W(f), u);
  assert.equal(L.mime(W("device/flash.mjs")), "text/javascript");
  assert.equal(L.mime(W("assets/theme.css")), "text/css");
  assert.equal(L.mime(W("assets/render/home.webp")), "image/webp");
  assert.equal(L.mime(W("assets/render/clips/play.webm")), "video/webm");
  assert.equal(L.mime(W("device/index.html")), "text/html; charset=utf-8");
  assert.equal(L.mime(W("assets/fonts/IBMPlexMono-Regular-Latin1.woff2")), "font/woff2");
  // the palette module folder: served as-is, module scripts need a JS type
  for (const [f, t] of [["registry.mjs", "text/javascript"], ["palette.mjs", "text/javascript"],
    ["palette.css", "text/css"], ["arg-vectors.json", "application/json"], ["example.html", "text/html; charset=utf-8"]]) {
    assert.equal(L.resolve(`app://sprl/assets/palette/${f}`), W(`assets/palette/${f}`), f);
    assert.equal(L.mime(W(`assets/palette/${f}`)), t, f);
  }
});

test("protocol: allowlist and traversal -> 404", () => {
  for (const u of [
    "app://sprl/app.js", "app://sprl/index.html.bak", "app://sprl/sprl.js/x", "app://sprl/test/run.mjs", "app://sprl/README.md", "app://sprl/events",
    "app://sprl/device", // a dir without its slash: not a file
    "app://sprl/../sprl_sim.py", "app://sprl/device/../../sprl_sim.py", "app://sprl/device/%2e%2e/%2e%2e/sprl_sim.py",
    "app://sprl/device/..%2f..%2fsprl_sim.py", "app://sprl/device/%2e%2e%2fapp.js", "app://sprl/%2e%2e/web/device/index.html",
    "app://sprl/device/..%5c..%5capp.js", "app://sprl/device/a%00.html", "app://sprl/device/%E0%A4%A",
    "app://sprl/devicex/index.html", "app://sprl/device%2f..%2fapp.js",
    "app://other/device/", "file:///etc/passwd", "http://127.0.0.1/device/", "not a url",
  ]) assert.equal(L.resolve(u), null, u);
});

test("protocol: load() serves files, 404s dirs, misses and symlinks out of a SERVED dir", async () => {
  const d = (await L.load("app://sprl/device/"));
  assert.match(d.body.toString(), /page\.mjs/);
  assert.equal(d.type, "text/html; charset=utf-8");
  assert.equal(await L.load("app://sprl/device/nope.html"), null);
  const js = await L.load("app://sprl/sprl.js");
  assert.match(js.body.toString(), /USB_PID/);
  assert.equal(js.type, "text/javascript");
  assert.equal((await L.load("app://sprl/assets/fonts/Inter-Medium-latin.woff2")).type, "font/woff2");
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "sprl-desk-"));
  try {
    fs.mkdirSync(path.join(tmp, "device/sub"), { recursive: true });
    fs.writeFileSync(path.join(tmp, "secret.txt"), "x");
    fs.symlinkSync(path.join(tmp, "secret.txt"), path.join(tmp, "sprl.js")); // a SERVED_FILES symlink: refused
    assert.equal(await L.load("app://sprl/sprl.js", tmp), null);
    fs.writeFileSync(path.join(tmp, "device/ok.txt"), "ok");
    fs.symlinkSync(path.join(tmp, "secret.txt"), path.join(tmp, "device/link.txt"));
    assert.equal((await L.load("app://sprl/device/ok.txt", tmp)).body.toString(), "ok");
    assert.equal(await L.load("app://sprl/device/link.txt", tmp), null);
    assert.equal(await L.load("app://sprl/device/sub", tmp), null);
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});

test("permissions: serial + clipboard writes only, app:// only", () => {
  assert.ok(L.permissionOk("serial", "app://sprl"));
  assert.ok(L.permissionOk("clipboard-sanitized-write", "app://sprl/device/"));
  assert.equal(L.permissionOk("clipboard-sanitized-write", "http://127.0.0.1:8766"), false);
  assert.equal(L.permissionOk("clipboard-read", "app://sprl"), false);
  assert.equal(L.permissionOk("midi", "app://sprl"), true); // the SP-1 as doom's controller
  assert.equal(L.permissionOk("midiSysex", "app://sprl"), false);
  assert.equal(L.permissionOk("midi", "http://example.com"), false);
  assert.ok(L.permissionOk("serial", "app://sprl/device/"));
  for (const [perm, origin] of [["serial", "http://127.0.0.1:8766"], ["serial", "app://other"], ["serial", "app://x@sprl"], ["serial", "app://sprl.evil"],["serial", "file:///"],
    ["serial", ""], ["serial", undefined], ["usb", "app://sprl"], ["hid", "app://sprl"], ["media", "app://sprl"], ["notifications", "app://sprl"]])
    assert.equal(L.permissionOk(perm, origin), false, `${perm} ${origin}`);
});

test("device filter: VID 1209 / 2367 (decimal strings), serial, app:// only", () => {
  const port = (vid, pid = "1") => ({ portId: "p", portName: "ttyACM0", vendorId: vid, productId: pid });
  const dev = (o) => ({ deviceType: "serial", origin: "app://sprl", device: port(String(0x1209)), ...o });
  assert.ok(L.deviceOk(dev({})));
  assert.ok(L.deviceOk(dev({ device: port(String(0x2367), String(0x1701)) })));
  for (const o of [{ device: port("1209") }, { device: port("2367") }, { device: port("0x1209") }, { device: port(String(0x2341)) },
    { device: port(undefined) }, { device: port("") }, { device: port(" 4617") }, { device: null },
    { deviceType: "usb" }, { deviceType: "hid" }, { origin: "http://127.0.0.1:8766" }, { origin: "app://evil" }])
    assert.equal(L.deviceOk(dev(o)), false, JSON.stringify(o));
  assert.equal(L.deviceOk(null), false);
  // what Electron really passes the device permission handler at open() (captured from a TE bootloader)
  const real = { name: "stem player", product_id: 5889, serial_number: "D4FEDDDF9D76", vendor_id: 9063 };
  assert.ok(L.deviceOk(dev({ device: real })));
  for (const v of [0x2341, "9063x", null, undefined]) assert.equal(L.deviceOk(dev({ device: { ...real, vendor_id: v } })), false, String(v));
  const list = [port("4617", "5"), port("9025", "67"), port("9063", "5889"), port(undefined)];
  assert.deepEqual(L.ports(list), [list[0], list[2]]);
});

test("udev: command builder + run with spawn mocked (no pkexec)", async () => {
  assert.deepEqual(L.udevArgv(), ["pkexec", "sh", "-c",
    "umask 022 && cat > /etc/udev/rules.d/60-sprl.rules && udevadm control --reload && udevadm trigger"]);
  assert.match(L.udevShown(), /^pkexec sh -c '.*udevadm trigger' < tools\/udev\/60-sprl\.rules$/);
  assert.ok(fs.readFileSync(L.RULES, "utf8").includes('ATTRS{idVendor}=="2367"'));
  const calls = [];
  const mock = (code, err = "") => (cmd, args, opts) => {
    const p = new EventEmitter();
    p.stderr = new EventEmitter();
    p.stdin = { end: (s) => { calls.push({ cmd, args, opts, stdin: s }); setImmediate(() => { if (err) p.stderr.emit("data", Buffer.from(err)); p.emit("close", code); }); } };
    return p;
  };
  assert.deepEqual(await L.runUdev(mock(0), "RULES\n"), { code: 0, err: "" });
  assert.equal(calls[0].cmd, "pkexec");
  assert.deepEqual([calls[0].cmd, ...calls[0].args], L.udevArgv());
  assert.equal(calls[0].stdin, "RULES\n"); // the text that was shown is what gets installed
  assert.deepEqual(await L.runUdev(mock(126, "dismissed"), "R"), { code: 126, err: "dismissed" });
  const broken = () => { const p = new EventEmitter(); p.stdin = { end() { p.emit("error", new Error("ENOENT")); } }; return p; };
  assert.equal((await L.runUdev(broken, "R")).code, -1);
});

test("udev launch check: installed / missing / outdated (byte for byte)", () => {
  const want = fs.readFileSync(L.RULES);
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "sprl-udev-"));
  const f = path.join(tmp, "60-sprl.rules");
  try {
    assert.equal(L.udevState(f, want), "missing");
    fs.writeFileSync(f, want);
    assert.equal(L.udevState(f, want), "installed");
    fs.writeFileSync(f, Buffer.concat([want, Buffer.from("\n")]));
    assert.equal(L.udevState(f, want), "outdated"); // one extra byte
    fs.writeFileSync(f, want.toString().replace(/\n/g, "\r\n"));
    assert.equal(L.udevState(f, want), "outdated");
    fs.writeFileSync(f, "");
    assert.equal(L.udevState(f, want), "outdated");
    assert.equal(L.udevState(tmp, want), "outdated"); // a dir there: not ours
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true });
  }
  assert.equal(L.UDEV_DEST, "/etc/udev/rules.d/60-sprl.rules");
  assert.ok(L.udevArgv()[3].includes(`cat > ${L.UDEV_DEST} `));
});

test("start page: --page=<name> == the palette's sprl.go.<name> == sprl studio --page choices", async () => {
  const doc = JSON.parse(fs.readFileSync(W("assets/commands.json"), "utf8"));
  const go = doc.commands.filter((c) => c.id.startsWith("sprl.go."));
  assert.deepEqual(go.map((c) => c.run.cli.cmd), Object.keys(L.PAGES).map((p) => ["studio", `--page=${p}`]));
  const { NAV } = await import("../../web/assets/commands.mjs");
  for (const c of go) assert.equal(NAV[c.run.browser.handler], "../" + L.PAGES[c.id.slice(8)], c.id);
  assert.equal(Object.keys(NAV).length, go.length);
  const py = fs.readFileSync(path.join(REPO, "scripts/sprl_cmds/commands.py"), "utf8").match(/^STUDIO_PAGES = \(([^)]*)\)/m)[1];
  assert.deepEqual([...py.matchAll(/"([^"]+)"/g)].map((m) => m[1]), Object.keys(L.PAGES));
  assert.equal(L.startUrl(["electron", "tools/desktop"]), "app://sprl/device/");
  assert.equal(L.startUrl(["electron", "tools/desktop", "--page=flash"]), "app://sprl/device/#flash");
  assert.equal(L.startUrl(["electron", "--page=led"]), "app://sprl/editors/led.html");
  for (const bad of ["--page=../x", "--page=constructor", "--page=", "--page=__proto__", "--potato=yes", "--potato="])
    assert.equal(L.startUrl([bad]), "app://sprl/device/", bad);
  // `sprl studio --potato <mode>`: a query the page remembers, before any hash
  assert.equal(L.startUrl(["electron", "--potato=on"]), "app://sprl/device/?potato=on");
  assert.equal(L.startUrl(["electron", "--page=spike", "--potato=off"]), "app://sprl/device/?potato=off#spike");
  assert.equal(L.startUrl(["--potato=auto", "--page=preview"]), "app://sprl/preview/?potato=auto");
  assert.match(fs.readFileSync(path.resolve(L.WEB, "../desktop/main.js"), "utf8"), /win\.loadURL\(L\.startUrl\(process\.argv\)\)/);
});

test("main.js: hardened window, udev item linux-only and never automatic", () => {
  const src = fs.readFileSync(path.resolve(L.WEB, "../desktop/main.js"), "utf8");
  for (const s of ["contextIsolation: true", "nodeIntegration: false", "sandbox: true", "standard: true", "secure: true",
    "supportFetchAPI: true", 'process.platform === "linux"', 'action: "deny"'])
    assert.ok(src.includes(s), s);
  assert.equal(src.match(/runUdev\(/g).length, 1); // only inside udevSetup, after the confirm dialog
  assert.ok(src.indexOf("runUdev(") > src.indexOf("if (response !== 1) return;"));
  // launch check: only on linux, and it leads only to the same confirm flow
  assert.match(src, /if \(process\.platform === "linux"\) udevCheck\(\);/);
  assert.equal(src.match(/udevCheck\(\)/g).length, 2); // definition + the linux-only call
  assert.match(src, /if \(response === 0\) await udevSetup\(\);/);
  assert.ok(src.includes('buttons: ["Set up now…", "Not now"]')); // no "don't ask again"
  assert.ok(!/localStorage|writeFile|userData/.test(src)); // nothing persists a dismissal
});

test("agent proxy: app://sprl/agent-api/<name> -> /agent/<name>, right method only", () => {
  const ok = [["app://sprl/agent-api/state", "GET", "/agent/state"], ["app://sprl/agent-api/events", "GET", "/agent/events"],
    ["app://sprl/agent-api/state?since=4", "GET", "/agent/state?since=4"], ["app://sprl/agent-api/decide", "POST", "/agent/decide"],
    ["app://sprl/agent-api/stop", "POST", "/agent/stop"], ["app://sprl/agent-api/resume", "POST", "/agent/resume"],
    ["app://sprl/agent-api/run", "POST", "/agent/run"]];
  for (const [u, m, want] of ok) assert.equal(L.agentRoute(u, m), want, u);
  for (const [u, m] of [["app://sprl/agent-api/state", "POST"], ["app://sprl/agent-api/stop", "GET"], ["app://sprl/agent-api/", "GET"],
    ["app://sprl/agent-api/constructor", "GET"], ["app://sprl/agent-api/state/x", "GET"], ["app://sprl/agent-api/../agent/state", "GET"],
    ["app://sprl/agent-api/%73tate", "GET"], ["app://other/agent-api/state", "GET"], ["app://x@sprl/agent-api/state", "GET"],
    ["http://127.0.0.1:1/agent-api/state", "GET"], ["app://sprl/agent/state", "GET"], ["not a url", "GET"]])
    assert.equal(L.agentRoute(u, m), null, `${m} ${u}`);
  // the static resolver never serves the proxy's paths
  assert.equal(L.resolve("app://sprl/agent-api/state"), null);
});

test("agent proxy: agent dir + run file (live pid running sprl_agent.py, loopback http only)", async () => {
  assert.equal(L.agentDir({ SPRL_AGENT_DIR: "/x" }), "/x");
  assert.equal(L.agentDir({ XDG_RUNTIME_DIR: "/run/user/7" }), "/run/user/7/sprl-agent");
  assert.equal(L.agentDir({}, 7, "/tmp"), "/tmp/sprl-agent-7");
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "sprl-agent-"));
  const { spawn } = await import("node:child_process");
  const agent = spawn(process.execPath, ["-e", "setTimeout(() => {}, 30000)", "sprl_agent.py"]);
  const other = spawn(process.execPath, ["-e", "setTimeout(() => {}, 30000)"]);
  const run = (o) => fs.writeFileSync(path.join(tmp, "agent.json"), JSON.stringify(o));
  const good = { pid: agent.pid, http: "http://127.0.0.1:4567/", token: "tok", target: "sim" };
  try {
    assert.equal(L.agentInfo(tmp), null); // no file
    run(good);
    assert.deepEqual(L.agentInfo(tmp), { http: good.http, token: "tok", target: "sim" });
    for (const bad of [{ pid: other.pid }, { pid: 999999999 }, { pid: "1" }, { http: "http://evil.example:80/" },
      { http: "http://127.0.0.1:4567/x/" }, { http: "https://127.0.0.1:4567/" }, { token: "" }, { token: 5 }]) {
      run({ ...good, ...bad });
      assert.equal(L.agentInfo(tmp), null, JSON.stringify(bad));
    }
    fs.writeFileSync(path.join(tmp, "agent.json"), "{not json");
    assert.equal(L.agentInfo(tmp), null);
  } finally {
    agent.kill();
    other.kill();
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});

test("agent proxy: token only upstream, never in the renderer's URL or response; SSE streams through", async () => {
  const http = await import("node:http");
  const seen = [];
  const up = http.createServer((q, s) => {
    let body = "";
    q.on("data", (b) => (body += b));
    q.on("end", () => {
      seen.push({ url: q.url, method: q.method, auth: q.headers.authorization, ctype: q.headers["content-type"], body });
      if (q.url === "/agent/events") {
        s.writeHead(200, { "Content-Type": "text/event-stream", "X-Secret": "tok" });
        s.write('data: {"seq":1}\n\n'); // the second event only after the first one arrived: streamed, not buffered
        up.next = () => s.end('data: {"seq":2}\n\n');
        return;
      }
      s.writeHead(200, { "Content-Type": "application/json", "Set-Cookie": "t=tok" });
      s.end(JSON.stringify({ ok: true }));
    });
  });
  await new Promise((r) => up.listen(0, "127.0.0.1", r));
  const info = { http: `http://127.0.0.1:${up.address().port}/`, token: "tok" };
  const req = (url, method = "GET", body = "") => ({ url, method, arrayBuffer: async () => new TextEncoder().encode(body).buffer });
  try {
    const r = await L.agentProxy(req("app://sprl/agent-api/state?since=2"), info);
    assert.equal(r.status, 200);
    assert.deepEqual(await r.json(), { ok: true });
    assert.deepEqual([...r.headers.keys()].sort(), ["cache-control", "content-type"]); // no upstream headers
    const p = await L.agentProxy(req("app://sprl/agent-api/decide", "POST", '{"id":"a","allow":false}'), info);
    assert.equal(p.status, 200);
    assert.deepEqual(seen.map((s) => [s.url, s.method, s.auth]),
      [["/agent/state?since=2", "GET", "Bearer tok"], ["/agent/decide", "POST", "Bearer tok"]]);
    assert.equal(seen[1].ctype, "application/json");
    assert.equal(seen[1].body, '{"id":"a","allow":false}');
    // the renderer-facing side never holds the token
    for (const u of ["app://sprl/agent-api/state", "app://sprl/agent/"]) assert.ok(!u.includes("tok"));
    const ev = await L.agentProxy(req("app://sprl/agent-api/events"), info);
    assert.equal(ev.headers.get("content-type"), "text/event-stream");
    const rd = ev.body.getReader(), dec = new TextDecoder();
    assert.equal(dec.decode((await rd.read()).value), 'data: {"seq":1}\n\n');
    up.next();
    let rest = "";
    for (let c; !(c = await rd.read()).done;) rest += dec.decode(c.value);
    assert.equal(rest, 'data: {"seq":2}\n\n');
    // no server / refused path / wrong method
    const none = await L.agentProxy(req("app://sprl/agent-api/state"), null);
    assert.equal(none.status, 503);
    assert.match((await none.json()).start, /sprl agent mcp/);
    assert.equal((await L.agentProxy(req("app://sprl/agent-api/stop"), info)).status, 404);
    const gone = await L.agentProxy(req("app://sprl/agent-api/state"), { http: "http://127.0.0.1:1/", token: "tok" });
    assert.equal(gone.status, 503);
    assert.ok(!JSON.stringify(await gone.json()).includes("tok"));
  } finally {
    up.closeAllConnections?.();
    up.close();
  }
  // main.js: the proxy is the only agent route, and the token comes from the run file in main
  const src = fs.readFileSync(path.resolve(L.WEB, "../desktop/main.js"), "utf8");
  assert.match(src, /return L\.agentProxy\(req, L\.agentInfo\(L\.agentDir\(\)\)\);/);
  assert.ok(!/token/i.test(src.replace(/agentInfo/g, "")), "main.js handles no token itself");
  assert.ok(!/preload/.test(src), "no preload bridge");
});

test("stems route: a fake stems command writes 4 wavs; progress streams, the wavs serve by role, cancel, missing command", async () => {
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "sprl-stems-test-")), cmd = path.join(tmp, "stems");
  // the real script's contract: `stems SONG`, writes <root>/<song name>/{drums,bass,other,vocals}.wav, prints "<dir>  (peak x)"
  fs.writeFileSync(cmd, `#!${process.execPath}
const fs = require("fs"), path = require("path"), song = process.argv[2];
if (process.env.FAKE_STEMS === "slow") setTimeout(() => {}, 60000);
else {
  process.stderr.write("got " + fs.readFileSync(song, "utf8") + " in " + path.basename(song) + "\\n10%|#\\r50%|#####\\r");
  if (process.env.FAKE_STEMS === "fail") process.exit(3);
  const out = path.join(${JSON.stringify(tmp)}, "out", path.parse(song).name);
  fs.mkdirSync(out, { recursive: true });
  for (const r of ["drums", "bass", "other", "vocals"]) {
    const b = Buffer.alloc(48); b.write("RIFF", 0); b.writeUInt32LE(40, 4); b.write("WAVEfmt ", 8); b.writeUInt32LE(16, 16);
    b.writeUInt16LE(1, 20); b.writeUInt16LE(1, 22); b.writeUInt32LE(48000, 24); b.writeUInt32LE(96000, 28); b.writeUInt16LE(2, 32);
    b.writeUInt16LE(16, 34); b.write("data", 36); b.writeUInt32LE(4, 40); b.write(r.slice(0, 4), 44); fs.writeFileSync(path.join(out, r + ".wav"), b);
  }
  console.log(out + "  (peak 0.50)");
}
`, { mode: 0o755 });
  const req = (p, method = "GET", body = "") => new Request(`app://sprl/stems-api/${p}`, { method, ...(method === "POST" ? { body } : {}) });
  const events = async (r) => (await r.text()).trim().split("\n").map((l) => JSON.parse(l));
  const tmps = () => fs.readdirSync(os.tmpdir()).filter((n) => n.startsWith("sprl-stems-") && !n.startsWith("sprl-stems-test-")).sort();
  const before = tmps();
  try {
    assert.equal(L.stemsCmd({ SPRL_STEMS: "/opt/stems" }), "/opt/stems");
    assert.equal(L.stemsCmd({}), path.join(os.homedir(), ".local/bin/stems"));
    assert.equal((await L.stemsApi(req("stem/drums"), cmd)).status, 404); // nothing split yet
    // a split: the name reaches the command (no path parts), progress lines stream, done
    const r = await L.stemsApi(req("split?name=" + encodeURIComponent("../My Song.mp3"), "POST", "mix bytes"), cmd);
    assert.equal(r.headers.get("content-type"), "application/x-ndjson");
    const ev = await events(r);
    assert.deepEqual(ev.slice(0, 3).map((e) => e.line), ["got mix bytes in My Song.mp3", "10%|#", "50%|#####"]);
    assert.deepEqual(ev.at(-1), { done: true });
    for (const role of L.STEM_ROLES) {
      const s = await L.stemsApi(req(`stem/${role}`), cmd);
      assert.equal(s.headers.get("content-type"), "audio/wav");
      assert.equal(Buffer.from(await s.arrayBuffer()).subarray(44).toString(), role.slice(0, 4));
    }
    assert.deepEqual(tmps(), before, "the temp copy of the mix is removed");
    for (const p of ["stem/../../etc/passwd", "stem/mix", "stem/drums.wav", "split"]) assert.equal((await L.stemsApi(req(p), cmd)).status, 404, p);
    assert.equal((await L.stemsApi(new Request("app://other/stems-api/stem/drums"), cmd)).status, 404);
    // the command fails / cancel while running / busy
    process.env.FAKE_STEMS = "fail";
    assert.match((await events(await L.stemsApi(req("split?name=a.wav", "POST", "x"), cmd))).at(-1).error, /failed \(exit 3\)/);
    process.env.FAKE_STEMS = "slow";
    const slow = await L.stemsApi(req("split?name=a.wav", "POST", "x"), cmd);
    assert.equal((await L.stemsApi(req("split?name=b.wav", "POST", "x"), cmd)).status, 409);
    assert.equal((await L.stemsApi(req("cancel", "POST"), cmd)).status, 200);
    assert.deepEqual((await events(slow)).at(-1), { error: "split cancelled" });
    assert.deepEqual(tmps(), before);
    // no command: what to install, before anything is written
    const miss = await L.stemsApi(req("split?name=a.wav", "POST", "x"), path.join(tmp, "nope"));
    assert.equal(miss.status, 503);
    const m = await miss.json();
    assert.match(m.error, /no stems command at .*nope/);
    assert.match(m.install, /BS-Roformer-SW via audio-separator.*SPRL_STEMS/);
    const gone = await events(await L.stemsApi(req("split?name=a.wav", "POST", "x"), "no-such-stems-cmd-on-path"));
    assert.match(gone.at(-1).error, /can't run no-such-stems-cmd-on-path: ENOENT/);
    assert.deepEqual(tmps(), before);
  } finally {
    delete process.env.FAKE_STEMS;
    fs.rmSync(tmp, { recursive: true, force: true });
  }
  assert.match(fs.readFileSync(path.resolve(L.WEB, "../desktop/main.js"), "utf8"), /return L\.stemsApi\(req\);/);
});

let fail = 0;
for (const [name, fn] of tests) {
  try {
    await fn();
    console.log(`ok   ${name}`);
  } catch (e) {
    fail++;
    console.log(`FAIL ${name}\n${e.stack}`);
  }
}
console.log(`${tests.length - fail}/${tests.length} passed`);
process.exit(fail ? 1 : 0);
