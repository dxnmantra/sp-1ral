// SPDX-License-Identifier: Apache-2.0
// sprl studio: the parts of main.js that make decisions. No electron import, so node tests
// (test/run.mjs) can load it without a display.
"use strict";
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");

const WEB = path.resolve(__dirname, "..", "web");
const RULES = path.resolve(__dirname, "..", "udev", "60-sprl.rules");
const ORIGIN = "app://sprl";
// Same list as tools/sprl_sim.py SERVED (a test compares them): nothing else under tools/web is served.
const SERVED = ["preview", "editors", "catalog", "device", "assets", "agent", "sp-1ll"];
// Same list as tools/sprl_sim.py SERVED_FILES: single tools/web files served (the installer protocol).
const SERVED_FILES = ["sprl.js"];
// USB vendor ids allowed over Web Serial: pid.codes (our apps) and the TE bootloader.
const VIDS = [0x1209, 0x2367];
const TYPES = {
  ".html": "text/html; charset=utf-8", ".js": "text/javascript", ".mjs": "text/javascript",
  ".css": "text/css", ".json": "application/json", ".svg": "image/svg+xml", ".png": "image/png",
  ".webp": "image/webp", ".webm": "video/webm", ".woff2": "font/woff2", ".wasm": "application/wasm",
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
  if (parts.length === 1 && SERVED_FILES.includes(parts[0])) return path.join(web, parts[0]);
  if (parts.length < 2 || parts.some((s) => s === "." || s === "..") || !SERVED.includes(parts[0])) return null;
  const f = path.join(web, ...parts);
  return f.startsWith(path.join(web, parts[0]) + path.sep) ? f : null;
}

// `sprl studio --page <name>` (scripts/sprl_cmds/commands.py STUDIO_PAGES) -> path under ORIGIN.
// The same pages as the palette's sprl.go.<name> (tools/web/assets/commands.mjs NAV); a test compares them.
const PAGES = {
  device: "device/", flash: "device/#flash", spike: "device/#spike", editors: "editors/", led: "editors/led.html",
  input: "editors/input.html", manifest: "editors/manifest.html", catalog: "catalog/", preview: "preview/",
  agent: "agent/",
};
/** The first window's URL: --page=<name> from argv if it is a known page, else the device page.
 * --potato=auto|on|off (`sprl studio --potato`) adds ?potato=<mode>, which the page remembers. */
function startUrl(argv) {
  const name = argv.map((a) => /^--page=(.+)$/.exec(a)?.[1]).find(Boolean);
  const potato = argv.map((a) => /^--potato=(auto|on|off)$/.exec(a)?.[1]).find(Boolean);
  const [p, hash] = (Object.hasOwn(PAGES, name ?? "") ? PAGES[name] : PAGES.device).split("#");
  return `${ORIGIN}/${p}${potato ? `?potato=${potato}` : ""}${hash ? `#${hash}` : ""}`;
}

const mime = (f) => TYPES[path.extname(f).toLowerCase()] || "application/octet-stream";

/** The protocol handler's work: {body, type} for a served file, null for everything else.
 *  realpath so a symlink cannot lead out of its SERVED dir. */
async function load(url, web = WEB) {
  const f = resolve(url, web);
  if (!f) return null;
  try {
    const real = await fs.promises.realpath(f);
    const rel = path.relative(web, f), first = rel.split(path.sep)[0];
    const inside = rel === first // a SERVED_FILES file: itself, not a symlink to elsewhere
      ? real === path.join(await fs.promises.realpath(web), first)
      : real.startsWith((await fs.promises.realpath(path.join(web, first))) + path.sep);
    if (!inside || !(await fs.promises.stat(real)).isFile()) return null;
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

/** Electron gives the vendor two ways: select-serial-port's SerialPort.vendorId is a decimal string
 *  ("4617" = 0x1209); setDevicePermissionHandler's device (checked again at open()) has vendor_id, a number. */
const vidOk = (port) => {
  const v = port == null ? undefined : port.vendorId ?? port.vendor_id;
  return /^\d+$/.test(String(v)) && VIDS.includes(Number(v));
};

/** Permission check and request: serial, and clipboard writes (the copy buttons), only from app://.
 *  Never clipboard reads. */
const PERMS = ["serial", "clipboard-sanitized-write", "midi"]; // midi: the SP-1 as doom's controller and the device page's live view (no sysex)
const permissionOk = (permission, origin) => PERMS.includes(permission) && isApp(origin);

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

// ---- the agent server: app://sprl/agent-api/<name> -> its control HTTP (tools/sprl_agent.py) ----
// main.js reads the run file and adds the bearer token here; neither ever reaches the renderer,
// and the renderer still talks to app:// only.
const AGENT_API = { state: "GET", events: "GET", decide: "POST", stop: "POST", resume: "POST", run: "POST" };

/** Where the agent server keeps agent.json: tools/sprl_agent.py agent_dir(). */
function agentDir(env = process.env, uid = process.getuid?.() ?? 0, tmp = os.tmpdir()) {
  if (env.SPRL_AGENT_DIR) return env.SPRL_AGENT_DIR;
  return env.XDG_RUNTIME_DIR ? path.join(env.XDG_RUNTIME_DIR, "sprl-agent") : path.join(tmp, `sprl-agent-${uid}`);
}

/** {http, token, target} of a live agent server in dir, else null. Live as sprl_agent.read_run:
 *  the pid's command line runs sprl_agent.py (a stale pid may be anything by now). http must be
 *  http://127.0.0.1:<port>/, so the proxy never fetches anywhere else. */
function agentInfo(dir, proc = "/proc") {
  try {
    const info = JSON.parse(fs.readFileSync(path.join(dir, "agent.json"), "utf8"));
    if (!Number.isInteger(info.pid) || info.pid <= 0) return null;
    const argv = fs.readFileSync(path.join(proc, String(info.pid), "cmdline")).toString().split("\0");
    if (!argv.some((a) => a.endsWith("sprl_agent.py"))) return null;
    if (!/^http:\/\/127\.0\.0\.1:\d{1,5}\/$/.test(info.http) || typeof info.token !== "string" || !info.token) return null;
    return { http: info.http, token: info.token, target: info.target };
  } catch {
    return null;
  }
}

/** app://sprl/agent-api/<name>?query, with that endpoint's method -> "/agent/<name>?query", else null. */
function agentRoute(url, method) {
  if (!isApp(url)) return null;
  const u = new URL(url), m = /^\/agent-api\/([a-z]+)$/.exec(u.pathname);
  return m && Object.hasOwn(AGENT_API, m[1]) && AGENT_API[m[1]] === method ? `/agent/${m[1]}${u.search}` : null;
}

/** The protocol handler's agent-api work -> a Response. The upstream body streams through (SSE).
 *  The renderer gets status, body and content type only: no upstream headers, no token. */
async function agentProxy(req, info, fetchFn = fetch) {
  const json = (status, o) => new Response(JSON.stringify(o), { status, headers: { "Content-Type": "application/json" } });
  const route = agentRoute(req.url, req.method);
  if (!route) return json(404, { error: "no such agent endpoint" });
  if (!info) return json(503, { error: "no agent server running", start: "sprl agent mcp" });
  const post = req.method === "POST";
  let up;
  try {
    up = await fetchFn(info.http.slice(0, -1) + route, {
      method: req.method, signal: req.signal,
      headers: { Authorization: `Bearer ${info.token}`, ...(post ? { "Content-Type": "application/json" } : {}) },
      body: post ? Buffer.from(await req.arrayBuffer()) : undefined,
    });
  } catch {
    return json(503, { error: "agent server not reachable", start: "sprl agent mcp" });
  }
  return new Response(up.body, { status: up.status,
    headers: { "Content-Type": up.headers.get("content-type") || "application/json", "Cache-Control": "no-store" } });
}

// ---- stem split: app://sprl/stems-api/<split|cancel|stem/<role>> -> the host's `stems` command ----
// POST split?name=<file name>, body = the mix: written to a temp file, `<cmd> <file>` runs, its output
// lines stream back as NDJSON ({line}, then {done} or {error}). The command prints the folder it wrote
// drums/bass/other/vocals.wav to; GET stem/<role> serves those, from that folder only. One split at a time.
const STEM_ROLES = ["drums", "bass", "other", "vocals"]; // song.mjs ROLES
const STEMS_INSTALL = "install a `stems SONG` command (BS-Roformer-SW via audio-separator, writes drums/bass/other/vocals.wav " +
  "and prints the folder) at ~/.local/bin/stems, or point SPRL_STEMS at one";
const stemsCmd = (env = process.env) => env.SPRL_STEMS || path.join(os.homedir(), ".local", "bin", "stems");
const stemsJob = { proc: null, dir: null };

/** A printed line -> the folder holding the 4 wavs, or null. The script prints "<folder>  (peak 0.98)". */
function stemsDir(line) {
  const d = line.replace(/\s+\(peak .*\)$/, "").trim();
  return d && path.isAbsolute(d) && STEM_ROLES.every((r) => fs.existsSync(path.join(d, r + ".wav"))) ? d : null;
}

async function stemsApi(req, cmd = stemsCmd(), spawnFn = require("node:child_process").spawn) {
  const json = (status, o) => new Response(JSON.stringify(o), { status, headers: { "Content-Type": "application/json" } });
  if (!isApp(req.url)) return json(404, { error: "no such route" });
  const u = new URL(req.url), p = u.pathname.replace(/^\/stems-api\//, "");
  if (req.method === "GET" && /^stem\/(drums|bass|other|vocals)$/.test(p)) {
    if (!stemsJob.dir) return json(404, { error: "no split yet" });
    try {
      return new Response(await fs.promises.readFile(path.join(stemsJob.dir, p.slice(5) + ".wav")), { headers: { "Content-Type": "audio/wav", "Cache-Control": "no-store" } });
    } catch {
      return json(404, { error: "stem missing" });
    }
  }
  if (req.method === "POST" && p === "cancel") {
    stemsJob.proc?.kill("SIGTERM");
    return json(200, { ok: true });
  }
  if (req.method !== "POST" || p !== "split") return json(404, { error: "no such route" });
  if (stemsJob.proc) return json(409, { error: "a split is already running" });
  if (path.isAbsolute(cmd)) {
    try {
      fs.accessSync(cmd, fs.constants.X_OK);
    } catch {
      return json(503, { error: `no stems command at ${cmd}`, install: STEMS_INSTALL });
    }
  }
  // the song's own name: the command names its output folder after it
  let name = path.basename(String(u.searchParams.get("name") || "")).replace(/[\0\\]/g, "_");
  if (!name || /^\.+$/.test(name)) name = "mix.wav";
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "sprl-stems-")), file = path.join(tmp, name);
  fs.writeFileSync(file, Buffer.from(await req.arrayBuffer()));
  const proc = spawnFn(cmd, [file], { stdio: ["ignore", "pipe", "pipe"] });
  stemsJob.proc = proc;
  stemsJob.dir = null;
  const enc = new TextEncoder();
  return new Response(new ReadableStream({
    start(ctrl) {
      const send = (o) => { try { ctrl.enqueue(enc.encode(JSON.stringify(o) + "\n")); } catch { /* reader gone */ } };
      let dir = null, ended = false;
      const lines = (b) => { for (const l of String(b).split(/[\r\n]+/)) if (l.trim()) { dir = stemsDir(l) || dir; send({ line: l.trimEnd() }); } };
      proc.stdout?.on("data", lines);
      proc.stderr?.on("data", lines);
      const end = (o) => {
        if (ended) return;
        ended = true;
        stemsJob.proc = null;
        fs.rmSync(tmp, { recursive: true, force: true });
        send(o);
        try { ctrl.close(); } catch { /* reader gone */ }
      };
      proc.on("error", (e) => end({ error: `can't run ${cmd}: ${e.code || e.message}`, install: STEMS_INSTALL }));
      proc.on("close", (code, sig) => {
        if (code === 0 && dir) { stemsJob.dir = dir; return end({ done: true }); }
        end({ error: sig ? "split cancelled" : code === 0 ? "the stems command did not print a folder with the 4 wavs" : `the stems command failed (exit ${code})` });
      });
    },
    cancel() { proc.kill("SIGTERM"); }, // the page stopped reading
  }), { headers: { "Content-Type": "application/x-ndjson", "Cache-Control": "no-store" } });
}

module.exports = { WEB, RULES, ORIGIN, SERVED, SERVED_FILES, VIDS, PAGES, startUrl, resolve, load, mime, isApp, permissionOk, deviceOk, ports, UDEV_DEST, udevState, udevArgv, udevShown, runUdev,
  AGENT_API, agentDir, agentInfo, agentRoute, agentProxy, STEM_ROLES, stemsCmd, stemsDir, stemsApi };
