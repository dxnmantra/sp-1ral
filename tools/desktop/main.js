// SPDX-License-Identifier: Apache-2.0
// sprl studio: the tools/web pages in a desktop window, with Web Serial.
// Pages load from app://sprl/ (read-only tools/web, SERVED dirs only); nothing remote loads.
"use strict";
const { app, BrowserWindow, Menu, dialog, protocol, session } = require("electron");
const { spawn } = require("node:child_process");
const fs = require("node:fs");
const L = require("./lib.js");

protocol.registerSchemesAsPrivileged([
  { scheme: "app", privileges: { standard: true, secure: true, supportFetchAPI: true } },
]);
app.setName("sprl studio");

const PAGES = [["Device", "device/"], ["Editors", "editors/"], ["Catalog", "catalog/"], ["Preview (needs sprl run)", "preview/"], ["Agent", "agent/"]];
const hex = (v) => Number(v).toString(16).padStart(4, "0");
let win;

function lockSession(ses) {
  protocol.handle("app", async (req) => {
    // the agent window and the palette's host route: proxied in main, which adds the bearer (lib.js)
    if (new URL(req.url).pathname.startsWith("/agent-api/")) return L.agentProxy(req, L.agentInfo(L.agentDir()));
    // the sp-1ll page's "split into stems": runs the host's stems command (lib.js)
    if (new URL(req.url).pathname.startsWith("/stems-api/")) return L.stemsApi(req);
    const r = req.method === "GET" || req.method === "HEAD" ? await L.load(req.url) : null;
    return r ? new Response(r.body, { headers: { "Content-Type": r.type, "Cache-Control": "no-store" } }) : new Response("not found", { status: 404 });
  });
  // No remote content: only our own scheme, blob:/data: the pages make, and devtools.
  ses.webRequest.onBeforeRequest((d, cb) => cb({ cancel: !/^(app|blob|data|devtools):/.test(d.url) }));
  ses.setPermissionRequestHandler((_wc, perm, cb, d) => cb(L.permissionOk(perm, d && d.requestingUrl)));
  ses.setPermissionCheckHandler((_wc, perm, origin) => L.permissionOk(perm, origin));
  ses.setDevicePermissionHandler((d) => L.deviceOk(d));
  ses.on("select-serial-port", async (e, list, wc, cb) => {
    e.preventDefault();
    const ports = L.ports(list);
    const w = BrowserWindow.fromWebContents(wc);
    if (!ports.length) {
      await dialog.showMessageBox(w, { type: "info", message: "start the installer on the sp-1",
        detail: "installing apps and uploading songs: plug in usb, open the launcher menu, press track 1, then tap function.\n\n" +
          "flashing firmware: power off, hold track 1 + track 4, plug in usb-c, let go when track 1 lights.\n\n" +
          "the console: start the spike app." });
      return cb("");
    }
    const labels = ports.map((p) => `${p.displayName || p.portName}  ${hex(p.vendorId)}:${hex(p.productId)}  ${p.portName}`);
    const { response } = await dialog.showMessageBox(w, {
      type: "question", message: "Pick a serial port", buttons: [...labels, "Cancel"], cancelId: labels.length, noLink: true,
    });
    cb(response < ports.length ? ports[response].portId : "");
  });
  ses.on("will-download", (_e, item, wc) => {
    if (!/^blob:app:\/\/sprl\//.test(item.getURL())) return item.cancel();
    const p = dialog.showSaveDialogSync(BrowserWindow.fromWebContents(wc), { defaultPath: item.getFilename() });
    if (p) item.setSavePath(p);
    else item.cancel();
  });
}

const WHY = "The udev rule lets you open the SP-1's USB serial ports without root and keeps ModemManager " +
  "off them (its AT-command probes break flashing and the installer).";

// Linux, every launch: offer the setup while the rule is missing or differs from tools/udev.
// "Not now" only skips it for this run; there is no "don't ask again".
async function udevCheck() {
  const state = L.udevState(L.UDEV_DEST, fs.readFileSync(L.RULES));
  if (state === "installed") return;
  const { response } = await dialog.showMessageBox(win, {
    type: "info", title: "Device access (Linux)",
    message: state === "missing" ? `The SP-1 udev rule is not installed (${L.UDEV_DEST}).` : `${L.UDEV_DEST} differs from tools/udev/60-sprl.rules.`,
    detail: WHY, buttons: ["Set up now…", "Not now"], defaultId: 0, cancelId: 1, noLink: true,
  });
  if (response === 0) await udevSetup();
}

async function udevSetup() {
  const rules = fs.readFileSync(L.RULES);
  const { response } = await dialog.showMessageBox(win, {
    type: "warning", title: "Set up device access (Linux)", message: "Install the udev rule for SP-1 USB devices?",
    detail: `${WHY}\n\nThis runs as root (pkexec asks for your password):\n\n${L.udevShown()}\n\n` +
      `It writes ${L.UDEV_DEST}, reloads udev and re-triggers devices. The rule file:\n\n${rules}`,
    buttons: ["Cancel", "Install"], defaultId: 0, cancelId: 0, noLink: true,
  });
  if (response !== 1) return;
  const r = await L.runUdev(spawn, rules);
  await dialog.showMessageBox(win, r.code === 0
    ? { type: "info", message: "Rule installed. Unplug the SP-1 and plug it back in." }
    : { type: "error", message: `Not installed (exit ${r.code}).`, detail: r.err });
}

function menu() {
  const go = PAGES.map(([label, p]) => ({ label, click: () => win.loadURL(`${L.ORIGIN}/${p}`) }));
  const linux = process.platform === "linux" ? [{ type: "separator" }, { label: "Set up device access (Linux)…", click: udevSetup }] : [];
  return Menu.buildFromTemplate([
    { label: "sprl", submenu: [...go, ...linux, { type: "separator" }, { role: "quit" }] },
    { role: "editMenu" },
    { role: "viewMenu" },
  ]);
}

app.on("web-contents-created", (_e, wc) => {
  wc.setWindowOpenHandler(() => ({ action: "deny" }));
  const stay = (e, url) => L.isApp(url) || e.preventDefault();
  wc.on("will-navigate", stay);
  wc.on("will-redirect", stay);
  wc.on("will-attach-webview", (e) => e.preventDefault());
});

app.whenReady().then(() => {
  lockSession(session.defaultSession);
  Menu.setApplicationMenu(menu());
  // Device image / app icon: placeholder, none yet.
  win = new BrowserWindow({
    width: 1100, height: 800, show: false, title: "sprl studio",
    webPreferences: { contextIsolation: true, nodeIntegration: false, sandbox: true },
  });
  win.once("ready-to-show", () => {
    win.show();
    if (process.platform === "linux") udevCheck();
  });
  win.loadURL(L.startUrl(process.argv)); // `sprl studio --page <name>`
});
app.on("window-all-closed", () => app.quit());
