# Desktop shell (`tools/desktop/`, `sprl studio`)

The `tools/web` pages (device: flash + spike tests, editors, catalog, preview) in a desktop
window with Web Serial, so no Chromium browser is needed. D-045.

**Untested on hardware**, like the device page itself.

## Run it

```sh
cd sp-1ral/tools/desktop && npm install   # once: electron, a dev dependency, nothing else
sprl studio                               # = npx electron tools/desktop
```

The **sprl** menu switches pages. Preview only shows something while `sprl run` serves a sim;
the window has no sim of its own, so its live parts stay idle here.

## What it allows

- Pages load from `app://sprl/`, a read-only map of `tools/web`: only the dirs in
  `tools/sprl_sim.py` `SERVED` (`/` = `preview/index.html`, a dir = its `index.html`, no
  listings). Everything else, `..` and symlinks out of a served dir included, is a 404.
- Nothing remote: requests other than `app:`, `blob:`, `data:` are cancelled; navigation off
  `app://sprl` and new windows are refused. `contextIsolation` on, `nodeIntegration` off,
  `sandbox` on, no preload.
- Web Serial only for `app://sprl` and only for USB vendors 1209 (pid.codes, our apps) and
  2367 (TE bootloader). The port picker is a plain dialog listing those ports. No other
  permission is granted.
- Downloads (editor exports, the spike log) ask where to save.

## Linux: device access

At every launch the app compares `/etc/udev/rules.d/60-sprl.rules` with
`tools/udev/60-sprl.rules` byte for byte. Missing or different: a prompt explains why the rule
is needed; **Set up now** leads to the install dialog, **Not now** skips it for this run only
(it asks again next launch). The same dialog is in the menu: **Set up device access (Linux)**.

The install dialog shows the rule file and the exact command, and runs it only after you click
**Install**:

```sh
pkexec sh -c 'umask 022 && cat > /etc/udev/rules.d/60-sprl.rules && udevadm control --reload && udevadm trigger' < tools/udev/60-sprl.rules
```

One password prompt; the rule text goes in on stdin, so what you saw is what gets installed.
Then unplug and replug the SP-1. Manual steps: `tools/udev/README.md`. Not on macOS/Windows.

## Files

- `main.js`: the window, protocol, session handlers and menu (electron only).
- `lib.js`: the decisions (path mapping, permission/device filters, udev check and command),
  no electron import.
- `test/run.mjs`: `node tools/desktop/test/run.mjs` (node built-ins only, no electron, no
  window, pkexec never run: `spawn` is mocked). CI runs it.

Device image / app icon: placeholder, none yet.
