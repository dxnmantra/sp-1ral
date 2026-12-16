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
  };
  for (const [u, f] of Object.entries(ok)) assert.equal(L.resolve(u), W(f), u);
  assert.equal(L.mime(W("device/flash.mjs")), "text/javascript");
  assert.equal(L.mime(W("device/index.html")), "text/html; charset=utf-8");
});

test("protocol: allowlist and traversal -> 404", () => {
  for (const u of [
    "app://sprl/sprl.js", "app://sprl/app.js", "app://sprl/test/run.mjs", "app://sprl/README.md", "app://sprl/events",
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
  assert.equal(await L.load("app://sprl/sprl.js"), null);
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "sprl-desk-"));
  try {
    fs.mkdirSync(path.join(tmp, "device/sub"), { recursive: true });
    fs.writeFileSync(path.join(tmp, "secret.txt"), "x");
    fs.writeFileSync(path.join(tmp, "device/ok.txt"), "ok");
    fs.symlinkSync(path.join(tmp, "secret.txt"), path.join(tmp, "device/link.txt"));
    assert.equal((await L.load("app://sprl/device/ok.txt", tmp)).body.toString(), "ok");
    assert.equal(await L.load("app://sprl/device/link.txt", tmp), null);
    assert.equal(await L.load("app://sprl/device/sub", tmp), null);
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});

test("permissions: serial only, app:// only", () => {
  assert.ok(L.permissionOk("serial", "app://sprl"));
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
