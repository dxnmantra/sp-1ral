# Browser installer (`tools/web/`)

A Web Serial page for the installer app (`apps/installer`, USB CDC ACM **1209:0006**,
CONTRACTS §6): INFO, LIST of the 32 library slots, push a `.sprl` (body first, COMMIT with the
header last), erase, boot a slot, exit to the launcher menu. Same protocol and checks as
`tools/sprl_install.py` / `sprl_pack.py inspect`, no Python needed.

**Untested on hardware**, like the installer's eMMC write path.

## Open it

No build step, no dependencies. Either:

- open `tools/web/index.html` straight from disk (`file://`), or
- serve the folder from any static host: `python3 -m http.server -d tools/web 8000`, then
  `http://localhost:8000/`. A non-localhost host must be `https://` (Web Serial needs a secure context).

Then: run the installer on the SP-1 (launcher menu → slot 0, or the first-flash bundle), click
**Connect**, pick "sp-1ral installer".

## Browser support

Web Serial = Chromium-family desktop browsers: Chrome, Edge, Brave, Opera, Vivaldi (89+).
Not Firefox, not Safari, not mobile browsers; the page says so. Use `tools/sprl_install.py` there.

## Linux

- **ModemManager** probes new CDC ACM ports with `AT` commands and can hold the port. The
  installer survives the junk (the page resyncs on connect, CONTRACTS §6 Host rules), but
  ModemManager may keep the port busy ("can't open the port"). Install the udev rule in
  `tools/udev/` (see the instructions there).
- Permission errors on `/dev/ttyACM*`: same place, or add your user to the serial group
  (`uucp` on Arch, `dialout` on Debian/Ubuntu).

## Files

- `sprl.js`: protocol (COBS, crc32, seq matching, resync, per-command timeouts) and `.sprl`
  checks. No DOM; `require("./sprl.js")` from node.
- `app.js`: the UI. `index.html`: the page.
- `device/`: the device page (`sprl web` → http://127.0.0.1:8766/device/, D-044): flash through
  the TE bootloader (`flash.mjs`, a port of `tools/te_flash.py`) and the spike's day-1 runner
  (`spike.mjs`); `page.mjs` is the glue. ES modules, so it needs a server, not `file://`.
- `test/run.mjs`: `node tools/web/test/run.mjs` (node built-ins only; needs `cc`, the workspace
  `.venv` python and a built `build/midi` or `build/template`). Runs the protocol end to end
  against the installer's real C core (`apps/installer/tests/host.c`, fake eMMC) and checks the
  request bytes against `sprl_install.py`. CI runs it.

## If a push is interrupted

The first WRITE to a slot invalidates its header (CONTRACTS §6), so after an unplug or error
mid-push the slot is **empty** until a push to it completes. Re-push the same file.
