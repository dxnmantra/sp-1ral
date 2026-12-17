# Browser installer (`tools/web/`)

A Web Serial page for the installer app (`apps/installer`, USB CDC ACM **1209:5370**,
CONTRACTS §6): INFO, LIST of the 64 library slots, push a `.sprl` (body first, COMMIT with the
header last), erase, boot a slot, exit to the launcher menu. Same protocol and checks as
`tools/sprl_install.py` / `sprl_pack.py inspect`, no Python needed.

The protocol client (`sprl.js`) and the installer's eMMC push/COMMIT path have run on hardware
through the studio's device page; this standalone page itself has not been used on a device yet.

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
  checks. No DOM; `require("./sprl.js")` from node. The one top-level file the servers serve
  (`SERVED_FILES`): the device page loads it for its slot list.
- `app.js`: the UI. `index.html`: the page.
- `device/`: the device page (`sprl web` → http://127.0.0.1:8766/device/): flash through
  the TE bootloader (`flash.mjs`, a port of `tools/te_flash.py`) and the spike's day-1 runner
  (`spike.mjs`); `page.mjs` is the glue. `panels.mjs`: the USB status strip (permitted ports by
  USB id), device information (INFO) and the read-only launcher slot list (LIST) through
  `sprl.js`; `studio.mjs` holds their pure logic. ES modules, so it needs a server, not `file://`.
- `agent/`: the agent window: an agent server's calls (time, tool, tier, args, status, result,
  channel), its pending approvals (server facts, the agent's reason labeled as its claim, the
  typed word for a flash) and a Stop / Resume button. In the studio it talks to
  `app://sprl/agent-api/` (main adds the token). In a plain browser: `sprl agent mcp --open-url`
  prints `http://127.0.0.1:N/agent/#t=TOKEN` to stderr; that server serves the page itself, the
  token stays in the `#fragment` and goes out only as a header. Anyone who reads that line can
  approve calls, so leave the flag off unless you need a browser. `agent.mjs` holds the pure logic
  (`page.mjs` the DOM). With no server running the page shows how to start one.
- `assets/`: shared by every page. `theme.css` (the one stylesheet: light, materials,
  components; `@font-face` for the bundled `fonts/`, Inter and IBM Plex Mono, SIL OFL 1.1),
  `copy.mjs` (copy buttons for host commands), `device.mjs` (the rendered SP-1 from `assets/render/manifest.json`: home picture,
  per-control clip and poster, live overlays; without it the pages keep their drawn device;
  potato mode shows posters and never fetches a clip: auto on reduced motion, save-data, 4 or fewer cores or 4 GB or
  less, or after a clip stalls, set with palette "Potato mode" or `sprl studio --potato on|off|auto`) and
  `sp1-front.svg` (the line drawing on the mod pages).
- `assets/commands.json` + `assets/palette/`: the command registry and the command palette
  (Ctrl+Shift+P or F1 on every page). The registry is the one list of commands the CLI, the
  palette and the agent server share; docs/CLI.md is generated from it. `assets/commands.mjs`
  mounts the palette on a page: commands of that page run its own functions, commands of another
  page open it, and host commands run on the agent server when one answers (hint "Run"), else
  copy the CLI command. API, schema and safety rules: `assets/palette/README.md`.
  `test/palette.mjs`: `node tools/web/test/palette.mjs` (no build output needed). CI runs it.
- `test/run.mjs`: `node tools/web/test/run.mjs` (node built-ins only; needs `cc`, the workspace
  `.venv` python and a built `build/midi` or `build/template`). Runs the protocol end to end
  against the installer's real C core (`apps/installer/tests/host.c`, fake eMMC) and checks the
  request bytes against `sprl_install.py`. CI runs it.
- `test/editors-browser.mjs`: `node tools/web/test/editors-browser.mjs` drives the mod editor
  pages in headless chromium/chrome (never a window; skips if neither is installed, fails under `CI=true`): clicks,
  typed values, refusals, saved and exported files, lowercase text, no dialogs, then packs the
  exports with `sprl_mod.py` (and runs the Lua if `lua` is installed). CI runs it.

## If a push is interrupted

The first WRITE to a slot invalidates its header (CONTRACTS §6), so after an unplug or error
mid-push the slot is **empty** until a push to it completes. Re-push the same file.
