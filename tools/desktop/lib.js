// SPDX-License-Identifier: Apache-2.0
// sprl studio: the parts of main.js that make decisions. No electron import, so node tests
// (test/run.mjs) can load it without a display.
"use strict";
const fs = require("node:fs");
const path = require("node:path");

const WEB = path.resolve(__dirname, "..", "web");
const RULES = path.resolve(__dirname, "..", "udev", "60-sprl.rules");
const ORIGIN = "app://sprl";
// Same list as tools/sprl_sim.py SERVED (a test compares them): nothing else under tools/web is served.
const SERVED = ["preview", "editors", "catalog", "device"];
// USB vendor ids allowed over Web Serial: pid.codes (our apps) and the TE bootloader.
const VIDS = [0x1209, 0x2367];
const TYPES = {
  ".html": "text/html; charset=utf-8", ".js": "text/javascript", ".mjs": "text/javascript",
  ".css": "text/css", ".json": "application/json", ".svg": "image/svg+xml", ".png": "image/png",
};

/** app://sprl/<dir>/<file> -> absolute path under tools/web/<SERVED dir>, or null (= 404). */
function resolve(url, web = WEB) {
  let u;
  try {
    u = new URL(url);
  } catch {
    return null;
  }
  if (u.protocol !== "app:" || u.host !== "sprl") return null;
  let p;
  try {
    p = decodeURIComponent(u.pathname);
  } catch {
    return null;
  }
  if (p === "/" || p === "/index.html") p = "/preview/index.html"; // as sprl_sim.Handler
  else if (p.endsWith("/")) p += "index.html"; // a dir: its index.html, never a listing
  if (p.includes("\0") || p.includes("\\")) return null;
  const parts = p.split("/").filter(Boolean);
  if (parts.length < 2 || parts.some((s) => s === "." || s === "..") || !SERVED.includes(parts[0])) return null;
  const f = path.join(web, ...parts);
  return f.startsWith(path.join(web, parts[0]) + path.sep) ? f : null;
}

const mime = (f) => TYPES[path.extname(f).toLowerCase()] || "application/octet-stream";

/** The protocol handler's work: {body, type} for a served file, null for everything else.
 *  realpath so a symlink cannot lead out of its SERVED dir. */
async function load(url, web = WEB) {
  const f = resolve(url, web);
  if (!f) return null;
  try {
    const real = await fs.promises.realpath(f);
    const top = await fs.promises.realpath(path.join(web, path.relative(web, f).split(path.sep)[0]));
    if (!real.startsWith(top + path.sep) || !(await fs.promises.stat(real)).isFile()) return null;
    return { body: await fs.promises.readFile(real), type: mime(real) };
  } catch {
    return null;
  }
}
const isApp = (url) => {
  try {
    const u = new URL(url); // node gives a non-special scheme the origin "null": compare the parts
    return u.protocol === "app:" && u.host === "sprl" && !u.username && !u.password && !u.port;
  } catch {
    return false;
  }
};

/** Electron gives SerialPort.vendorId as a decimal string ("4617" = 0x1209). */
const vidOk = (port) => port != null && /^\d+$/.test(String(port.vendorId)) && VIDS.includes(Number(port.vendorId));

/** setPermissionCheckHandler: only serial, only from app://. */
const permissionOk = (permission, origin) => permission === "serial" && isApp(origin);

/** setDevicePermissionHandler: only serial ports with an allowed VID, only from app://. */
const deviceOk = (d) => d != null && d.deviceType === "serial" && isApp(d.origin) && vidOk(d.device);

/** select-serial-port: ports the chooser may show. */
const ports = (list) => list.filter(vidOk);

const UDEV_DEST = "/etc/udev/rules.d/60-sprl.rules";

/** Launch check: "installed" if `file` holds exactly `expected` (Buffer), "missing" if absent, else "outdated". */
function udevState(file, expected) {
  let have;
  try {
    have = fs.readFileSync(file);
  } catch (e) {
    if (e.code === "ENOENT") return "missing";
    return "outdated"; // unreadable: can't prove it is ours, so offer the install again
  }
  return Buffer.compare(have, expected) === 0 ? "installed" : "outdated";
}

// One pkexec prompt; the rule text goes in on stdin, so what was shown is what is installed.
const UDEV_SH = `umask 022 && cat > ${UDEV_DEST} && udevadm control --reload && udevadm trigger`;
const udevArgv = () => ["pkexec", "sh", "-c", UDEV_SH];
const udevShown = () => `${udevArgv().slice(0, 3).join(" ")} '${UDEV_SH}' < tools/udev/60-sprl.rules`;

/** Run the udev install with `spawn` (child_process.spawn in the app, a mock in tests). Resolves to the exit code. */
function runUdev(spawn, rules) {
  return new Promise((res) => {
    const [cmd, ...args] = udevArgv();
    const p = spawn(cmd, args, { stdio: ["pipe", "ignore", "pipe"] });
    let err = "";
    p.stderr?.on("data", (b) => (err += b));
    p.on("error", (e) => res({ code: -1, err: String(e) }));
    p.on("close", (code) => res({ code, err }));
    p.stdin.end(rules);
  });
}

module.exports = { WEB, RULES, ORIGIN, SERVED, VIDS, resolve, load, mime, isApp, permissionOk, deviceOk, ports, UDEV_DEST, udevState, udevArgv, udevShown, runUdev };
