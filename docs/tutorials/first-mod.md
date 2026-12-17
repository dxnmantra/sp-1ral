# Tutorial: your first mod

A mod is Lua text plus data files that run inside `apps/engine` (docs/CONTRACTS.md §9,
docs/MOD-API.md). This tutorial designs an LED animation in the browser editor, packs it into
a `.sprlmod` and runs it in the engine on the virtual SP-1. On a device the same file goes
into a mod slot with `sprl_install.py mod push` (or the studio's catalog page) and runs in the
engine there; that path has not run on hardware yet. `docs/tutorials/check.sh` runs every `sh` block below verbatim
and writes every file block, in CI.

Work in the workspace root (see docs/tutorials/first-app.md).

## 1. Open the editors

The editors are static pages in `sp-1ral/tools/web/editors/`. Any running `sprl run` serves
them at `http://127.0.0.1:8765/editors/` (then they also show the sim's LEDs). Without a sim,
serve them yourself and open `http://127.0.0.1:8000/editors/` (Ctrl-C stops the server):

```sh
source .venv/bin/activate
python3 -m http.server --bind 127.0.0.1 --directory sp-1ral/tools/web 8000
```

## 2. Design the animation

In the **LED designer**, click LEDs to set their duty in the selected frame (LEDs 1..4 = Track
1..4, 5..8 = Play 1..4 top to bottom), set each frame's ms, add frames with **+ frame** and press
**Play** to preview. For this tutorial: a light running along Play 1..3, then Track 1 and
Play 4 dimmed, looping. **Save design** downloads the design as JSON; save it as
`my-mods/glow-design.json`:

```json my-mods/glow-design.json
{
  "loop": true,
  "frames": [
    {"ms": 200, "duty": [0, 0, 0, 0, 1, 0, 0, 0]},
    {"ms": 200, "duty": [0, 0, 0, 0, 0, 1, 0, 0]},
    {"ms": 200, "duty": [0, 0, 0, 0, 0, 0, 1, 0]},
    {"ms": 400, "duty": [0.25, 0, 0, 0, 0, 0, 0, 0.5]}
  ]
}
```

**Export leds.lua** downloads the file the mod reads. The same export without a browser:

```sh
mkdir -p my-mods/glow
node sp-1ral/tools/web/editors/export.mjs led my-mods/glow-design.json > my-mods/glow/leds.lua
```

`leds.lua` is a Lua chunk that returns the frames (10 bytes each: ms in 10 ms steps, then the
8 duties) and a small player (the engine has no JSON parser). The **input mapper** works the
same way for keys, combos, long presses and fader ranges (`inputs.lua`). The safety kit acts
on Track 1 + Track 4 (exit) and Function held 3 s (power off) whatever a mod's Lua does, as
long as the engine itself still runs (if no key responds, hold Function until the device
restarts, up to ~13 s; `MOD-API.md` § Safety kit); the mapper
refuses those gestures, Function long presses over 2.5 s and Play combined with a Track key,
and notes that a mapping on Track 1 or Track 4 alone also fires when the user leaves.
Limits (128 frames, 16 mappings) are checked against the engine's 64 KiB heap.

## 3. Manifest and main.lua

The **manifest editor** checks the fields against §9 (name up to 31 bytes, version up to 15,
author up to 63, permissions, the 8-LED icon) and exports `manifest.json`. Save it as
`my-mods/glow/manifest.json`:

```json my-mods/glow/manifest.json
{
  "name": "glow",
  "version": "1.0",
  "author": "me",
  "api": 1,
  "icon": 112,
  "permissions": [
    "led"
  ]
}
```

Then write `my-mods/glow/main.lua`. Data files reach the mod as strings in `files`; `load`
turns `leds.lua` into its table:

```lua my-mods/glow/main.lua
-- glow: plays the animation from the LED designer.
local anim = assert(load(files["leds.lua"]))()
anim.play()
log("glow started")
```

## 4. Pack and check

```sh
sprl mod pack my-mods/glow -o my-mods/glow.sprlmod
sprl mod check my-mods/glow.sprlmod
```

`check` prints the manifest, the files and the sha256 of the body, then `OK`.

## 5. Run it in the engine on the sim

Put the mod into slot 0 of a sim dir's eMMC image, then run the engine with that sim dir.
The engine starts the lowest valid slot by itself:

```sh
sprl mod sim-put my-mods/glow.sprlmod --sim-dir my-mods/sim --slot 0
SPRL_SIM_DIR=my-mods/sim sprl run sp-1ral/apps/engine --headless
```

The first run builds the engine into `build/engine-sim`. Then the Play LEDs step every
200 ms:

```text
{"t": 0, "led": "play_1", "pulse": 16384, "period": 16384}
{"t": 200, "led": "play_1", "pulse": 0, "period": 16384}
{"t": 200, "led": "play_2", "pulse": 16384, "period": 16384}
```

and `my-mods/sim/sim.log` has `mod: glow started`. Open the printed preview URL to watch it,
or `/editors/led.html` on the same server to compare with your design. Ctrl-C stops it.
Hold Track 1 + Track 4 to leave the mod (the sim then exits 10, like a return to the launcher).

If the mod fails (a Lua error, or more than 5,000 budget units in one 10 ms tick), the log
says `mod 'glow' (slot 0) stopped: <reason>` and the engine shows its menu; the mod is not
started again by itself until you start it from the menu (press Track 1).

To share a mod, list it in a catalog (docs/CONTRACTS.md §10, `sp-1ral/tools/sprl_catalog.py
entry`); the library page is `/catalog/` on the same server.
