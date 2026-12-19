# Desktop shell (`tools/desktop/`, `sprl studio`)

The `tools/web` pages (device: flash + spike tests, editors, catalog, preview, the agent window)
in a desktop window with Web Serial, so no Chromium browser is needed.

Used on hardware (one unit): flashing the spike and the launcher + installer bundle, and slot
installs from the device page.

## Run it

```sh
cd sp-1ral/tools/desktop && npm install   # once: electron, a dev dependency, nothing else
sprl studio                               # = npx electron tools/desktop
sprl studio --page=agent                  # open on one page (device, flash, spike, editors, led,
                                          # input, manifest, catalog, preview, agent)
sprl studio --potato on                   # posters, no fly-to clips (off | auto, the default); remembered
```

The **sprl** menu and the command palette (Ctrl+Shift+P or F1; "Go to ...") switch pages. The
**Agent** page watches and approves a running agent server's calls (docs/tutorials/agent.md).
Preview only shows something while `sprl run` serves a sim;
the window has no sim of its own, so its live parts stay idle here.

## What it allows

- Pages load from `app://sprl/`, a read-only map of `tools/web`: only the dirs in
  `tools/sprl_sim.py` `SERVED`, plus the files in `SERVED_FILES` (`sprl.js`, for the device
  page) (`/` = `preview/index.html`, a dir = its `index.html`, no listings). Everything else, `..` and symlinks out of a served dir included, is a 404.
- Nothing remote: requests other than `app:`, `blob:`, `data:` are canceled; navigation off
  `app://sprl` and new windows are refused. `contextIsolation` on, `nodeIntegration` off,
  `sandbox` on, no preload.
- Web Serial only for `app://sprl` and only for USB vendors 1209 (pid.codes, our apps) and
  2367 (TE bootloader). The port picker is a plain dialog listing those ports. No other
  permission is granted.
- Downloads (editor exports, the spike log) ask where to save.
- Two local routes out, in main only. The first: `app://sprl/agent-api/<state|events|decide|stop|resume|run>`
  goes to a running agent server's control HTTP (`sprl agent mcp`, `tools/sprl_agent.py`). Main
  reads `agent.json` from the agent dir, checks that its pid runs `sprl_agent.py` and that its
  address is `http://127.0.0.1:<port>/`, and adds the bearer token. The token never reaches the
  renderer; responses carry only status, body and content type. The events stream (SSE) passes
  through as a stream. No server: 503, and the Agent page shows how to start one.
- Palette commands that run on the host (`run.host`) execute through that route
  (`/agent-api/run`, the server's "studio" channel: device commands after the palette's
  confirm, destructive only with the exact typed word). The palette asks `/agent-api/state` each
  time it opens: while a server answers their hint is "Run"; with none it is "Copy CLI command"
  and they fall back to copying it.
- The second: the sp-1ll page's **split into stems** (one mix loaded, not named as a stem) runs a stems
  command on this machine through `app://sprl/stems-api/`: main writes the mix to a temp file,
  runs `~/.local/bin/stems <file>` (or `$SPRL_STEMS`), streams its output lines to the page
  (the button turns into cancel), then serves the 4 wavs from the folder the command printed;
  the page loads them as drums, bass, other, vocals in place of the mix. The command is yours to
  install: `stems SONG` separating with BS-Roformer-SW (audio-separator) into
  `drums/bass/other/vocals.wav` and printing that folder. Missing: the page says so. The temp
  copy is deleted; the stems stay in that folder and the model weights in the command's own
  cache. Nothing is uploaded or copied anywhere else. Separated stems are for personal use only.
  In a browser the button doesn't show. The page's folder queue can send each loose mix of a
  folder through the same route, one at a time (a tick, desktop only).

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
- `lib.js`: the decisions (path mapping, permission/device filters, udev check and command,
  the agent-api mapping and proxy, the stems route), no electron import.
- `test/run.mjs`: `node tools/desktop/test/run.mjs` (node built-ins only, no electron, no
  window, pkexec never run: `spawn` is mocked). CI runs it.

Device image / app icon: placeholder, none yet.
