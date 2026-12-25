# sp-1ral

Open-source multi-firmware launcher + SDK for the Teenage Engineering SP-1 stem player.

```
╔══════════════════════════════════════════════════════════════════════╗
║                                                                      ║
║    ★ ★ ★   A T T R I B U T I O N   ★ ★ ★                             ║
║                                                                      ║
║    YES, YOU ARE CREDITED.  YES, BY NAME.  YES, AT THE VERY TOP.      ║
║                                                                      ║
╚══════════════════════════════════════════════════════════════════════╝
```

> [!IMPORTANT]
> **Every borrowed line of code, every pin number and every byte offset in this repo came from
> someone else first.** They are listed here, by name, with exactly what was taken. Every license
> is honored to the letter; the full notices are in [sdk/THIRD_PARTY.md](sdk/THIRD_PARTY.md).
>
> **Think your work is in here and you're not on this list?** Open a
> [GitHub issue](https://github.com/dxnmantra/sp-1ral/issues). You'll be added the same day.
> No argument. No debate. ***Credited.***

| 🏆 who | 📦 what sp-1ral uses | 📜 license / form |
|---|---|---|
| **ericlewis** — [sp1-midi](https://github.com/ericlewis/sp1-midi) | board files, audio codec + charger drivers, bindings, `apps/midi` port, sim pin values | **MIT**, copied with notice ([sdk/THIRD_PARTY.md](sdk/THIRD_PARTY.md)) |
| **dustMason** (Jordan Sitkin) — [SP-66](https://github.com/dustMason/sp-66) | the `apps/sp66` port: three synthesized drum machines, codec setup, USB MIDI; with the Wakes, sp1-tape-looper, SP-1-dev, sp1-midi and feldd notices it carries. `apps/sp-1ll` reuses its codec setup | **MIT**, copied with notice ([sdk/THIRD_PARTY.md](sdk/THIRD_PARTY.md), `apps/sp66/NOTICE`, `apps/sp-1ll/NOTICE`) |
| **Worldwave** (Adara Barami) — [Wakes](https://github.com/Worldwave/Wakes) | the `apps/wakes` port: a semimodular synthesizer from Mutable Instruments Plaits, Marbles and Yarns code (Emilie Gillet, MIT), feldd's USB MIDI class; with the sp1-tape-looper, SP-1-dev and sp1-midi notices it carries | **MIT**, copied with notice ([sdk/THIRD_PARTY.md](sdk/THIRD_PARTY.md), `apps/wakes/NOTICE`) |
| **TimK** (tkt1000) — SP-1-dev wiki | pin map, hardware notes | cited in comments |
| **chattock** — [sp1-tape-looper](https://github.com/chattock/sp1-tape-looper) and firmware sources | startup/dispatch behavior, eMMC layout facts; the tape looper is also an inspiration for `apps/sp-1ll` | cited in comments |
| **Mounir Sakho** — [STEM TAPE](https://stemtape.com) | inspiration for `apps/sp-1ll`: the stem player as a performance instrument (no code used) | 🙏 inspiration |
| **the solderless.engineering authors** | bootloader entry, firmware upload flow | cited in comments |
| **marcabisamra** — [SP-1 knowledge base](https://github.com/marcabisamra/SP-1-knowledgebase-skill) | the reference library cited as `[ref: ...]` | cited in comments |
| **Lua.org, PUC-Rio** — [Lua 5.4](https://github.com/lua/lua) | the mod engine's interpreter | **MIT**, fetched at build time, notice in [sdk/THIRD_PARTY.md](sdk/THIRD_PARTY.md) |
| **the Zephyr Project** | the RTOS everything runs on | **Apache-2.0**, fetched at build time |
| **The Inter Project Authors** — [Inter](https://github.com/rsms/inter) | the studio's UI font (Latin subset, 400 + 500) | **SIL OFL 1.1**, bundled with its license ([tools/web/assets/fonts](tools/web/assets/fonts/README.md)) |
| **IBM Corp.** — [IBM Plex Mono](https://github.com/IBM/plex) | the studio's monospace font (Latin1, 400) | **SIL OFL 1.1**, bundled with its license ([tools/web/assets/fonts](tools/web/assets/fonts/README.md)) |
| **the Lines/Discord SP-1 community** | years of reverse engineering everyone builds on | 🙇 |

**▲ ▲ ▲  ALL CREDIT ABOVE. ALL OF IT. CHECK AGAIN IF YOU NEED TO.  ▲ ▲ ▲**

**Every hardware fact here is sourced and cited. Nothing is called working until it has run on a real SP-1.**

Keep several custom firmwares on the device and switch between them with the buttons, without a
PC. Firmware authors build against one SDK that hands them the hardware ready to use and aims to
keep the device recoverable ([recovery and its limits](docs/GETTING-STARTED.md#7-recovery-back-to-the-te-bootloader)).

> **Status: early hardware.** Run on a real SP-1: the spike, the launcher + installer bundle
> (flashed from the studio), eMMC library pushes and installs from the menu, and `apps/sp-1ll`
> (installed to a library slot and played; its songs and sets uploaded with `sprl_install.py`).
> Never run on hardware: the template, the mod engine and mods, `apps/sp66`, `apps/wakes`, and
> `apps/midi` since its SAADC fix (an earlier build froze a device).
> `te_flash.py` has flashed the bundle on that SP-1. The standalone browser installer page
> (`tools/web/index.html`) and the studio's own song and set upload have not been used on a device.

> **Warning:** flashing any custom firmware permanently replaces the stock TE firmware. No public
> stock binary exists to put it back. Don't experiment on an SP-1 you can't afford to lose.

## Quick start: from a stock SP-1 to playing your own song

No terminal and no build: a browser, a USB-C data cable and three downloads. Each part says
what has run on one real SP-1 so far and what has not. Read the warning
above first. **Part A replaces the stock Teenage Engineering firmware for good, and the first
song upload in part C overwrites the stock album for good. There is no way back from either.**

What you need:

- **Chrome or Edge on a desktop computer.** The pages talk to the SP-1 over Web Serial. Safari,
  Firefox and phone browsers do not have it; the pages say so when it is missing.
- **Linux only:** install the udev rule once, or the browser may not be able to open the port.
  This is the one place that needs a terminal. Download
  [tools/udev/60-sprl.rules](tools/udev/60-sprl.rules), then run the three commands in
  [tools/udev/README.md](tools/udev/README.md#install) and replug the SP-1.
- **Not tried on macOS or Windows by anyone we know of.** Everything so far ran from Linux. If
  you try it, please say how it went in a [GitHub issue](https://github.com/dxnmantra/sp-1ral/issues).
- From the [latest release](https://github.com/dxnmantra/sp-1ral/releases/latest):
  `sp-1ral-bundle.bin` (the launcher and the installer in one file), `installer.sprl` (the
  installer again, for the library: step B4 says why) and `sp-1ll.sprl` (the stem player app).
  Optional: `sp-1ral-bundle.bin.json`, which lets the Flash tab check the bundle, and
  `SHA256SUMS`.

LED names used below: Track 1-4 run left to right; Play 1 is the top Play LED, Play 4 the bottom.

### A. Install the launcher (once)

Flashing from this page has run on a real SP-1 with earlier builds. This release's bundle was
flashed there with the command-line tool `tools/te_flash.py`, which sends the same packets.

1. Open <https://dxnmantra.github.io/sp-1ral/device/> and stay on the **Flash** tab.
2. Under "1. Pick the firmware file", at "Firmware file (`.bin`)", choose `sp-1ral-bundle.bin`.
   The line at the bottom shows the file name and its size. Optional: in the `bundle.bin.json`
   field, choose `sp-1ral-bundle.bin.json`; the page then refuses a bundle that does not match it.
3. Check that the box "This firmware starts at **0x20000**" is ticked. The page ticks it itself
   when the file proves it; if it is not ticked, tick it. The **Flash…** button is now enabled.
4. Unplug the SP-1 and make sure it is off.
5. Hold **Track 1 + Track 4**, plug in the USB-C cable, and keep holding until the **Track 1
   LED** lights. Steady light = you are in the TE bootloader. You now have about 60 seconds.
   No light: unplug, check that the device is really off, and do this step again.
6. Click **Flash…**.
7. In the dialog "replace the firmware at 0x20000?", click **erase and flash**. This is the
   point of no return for the stock firmware.
8. In the browser's port list, pick the SP-1 bootloader (2367:1701) and confirm.
9. Wait. The page says "Flashing… keep the cable in." and the Track 1 LED blinks while it
   writes. Do not unplug.
10. It worked when the page says "Done: flashed, and the device restarted into the new firmware."
    and **Play 1** is lit steadily: the installer is running.

When it did not work:

- "Couldn't open the bootloader's serial port. Nothing was written.": the 60 seconds ran out.
  Repeat steps 4-6.
- Flash finished but no LED lights: enter the bootloader again (steps 4-5) and flash again.
  The TE bootloader itself is never written, so this gesture keeps working.
- Play 1 blinks fast: the installer found no usable storage. Please report it in a GitHub issue.
- The LEDs show a menu instead (some lit dimly, one blinking): the launcher opened its menu.
  See [docs/GETTING-STARTED.md](docs/GETTING-STARTED.md#5-what-you-should-see).

### B. Install sp-1ll

Installing to a slot from this page has run on a real SP-1, and so have these two files
(installer 0.10.0 and sp-1ll 0.99.0, pushed with the command-line tool). The installer must be
running (Play 1 lit) and the cable plugged in.

1. On the same page, in the panel **launcher slots**, click **connect installer…**.
2. In the browser's port list, pick "sp-1ral installer" (1209:5370) and confirm. It worked when
   the line under the buttons says "Library read: … of 64 slots in use." and the buttons
   **install…**, **start**, **erase** appear. "No device chosen": the installer is not running
   or, on Linux, the udev rule is missing.
3. The list shows 8 slots a page. Click slot 0.
4. Click **install…** and choose `installer.sprl`. The dialog says "installer 0.10.0: run on
   hardware." Click **install into slot 0**. Wait for
   "Slot 0: installer … installed." Slot 0 is where you find the installer again from the
   launcher menu, when you want to add songs. Without it, the way back to the installer is to
   repeat part A.
5. Click slot 1.
6. Click **install…** and choose `sp-1ll.sprl`.
7. The dialog says "sp-1ll 0.99.0: run on hardware." Click **install into slot 1**.
8. Wait for the progress bar. It worked when the line says "Slot 1: sp-1ll … installed." and
   slot 1 shows sp-1ll in the list.
9. Do not click **start** yet. Songs are uploaded through the installer, so do part C first.

If an install is interrupted (cable pulled, error), the slot is empty, never half-written.
Install the same file again. Any other image, one that is not on the project's list of images
run on hardware, is marked "untested": the dialog then asks you to type the word `UNTESTED`
before it installs or starts it.

### C. Make a song, upload it, play it

sp-1ll has played songs and sets (chords and granular) on one SP-1. Those were uploaded with
the command-line tool `tools/sprl_install.py`; the studio page's own upload, used below, has not
been confirmed on a device yet. Please say how it goes in a GitHub issue.

You need the stems of one song as audio files: **drums, bass, other, vocals**. Separate your
song with a stem separation tool of your choice. Name the files so that each has its role in
its name (`drums.wav`, `bass.wav`, `other.wav`, `vocals.wav`): the page finds the role by name.
WAV, FLAC, MP3, AAC/M4A and Ogg are accepted. One to four stems work. On the device, drums are
on fader 1, bass on 2, other on 3, vocals on 4.

**Load and check**

1. Open <https://dxnmantra.github.io/sp-1ral/sp-1ll/index.html>. The installer must still be
   running and plugged in. If the device page is still connected, close that tab first.
2. In the plate **sp-1ll on the device**, click **connect installer…** and pick the installer
   again. It worked when the line says "installer … connected." and then
   "no song catalog on this card yet." (or how many songs are on the card).
3. Click **load stems** and choose your files, or drop them onto the picture of the SP-1. The
   stems appear in the list under it. A stem in the wrong place: drop it onto its own column.
   A single finished mix without stems: tick **one mix, no separation**.
4. Wait for "load stems to detect." to be replaced by the result. The **song** plate now shows a
   tempo, a downbeat and a key, each marked as detected.
5. Check the tempo. Wrong by a factor of two: click **x2** or **÷2**. Otherwise type it into the
   **bpm** field or click **tap** in time with the song.
6. Check the downbeat on the **beat grid** plate: the grid lines must sit on the hits. Move it
   with **−1 beat**, **+1 beat**, **−10 ms**, **+10 ms**. A wrong downbeat makes every loop and
   cue land off the bar.
7. Check the key. Wrong: pick the right one in the **key** menu.

**Sound quality and processor room**

8. In the **upload** plate, choose **lo-fi**: `off`, `24k` (the page's default) or `12k`.
   The SP-1's processor has a fixed amount of work it can do, and sp-1ll refuses an effect
   rather than stutter. A refusal on the device is **all eight LEDs flashing twice**; nothing
   else changes. `24k` halves the reading and decoding work and leaves clearly more room for
   effects; it costs the very top end. `off` keeps the full sound and leaves the least room.
   `12k` sounds muffled, like an old sampler. **bits** 12 or 8 add grit; they save nothing.
9. If a line starting with "heavy song:" appears in the upload plate, the device will refuse
   effects. Use `24k` or fewer stems.

**What Function + Track does (one choice for the whole set)**

10. At the top of the page, switch the view from **simple** to **advanced**.
11. In the **performance** drawer, plate **settings**, set **function + track**:
    - `chords` (the default): strike a chord of the song's key.
    - `hot cues`: the song jumps to a cue. Type up to 7 cues into **hot cues** in the upload
      plate, as bar or bar.beat (`9 17 33.3`).
    - `loop rolls`: while held, Track 1 / 2 / 3 / 4 roll 1/4, 1/8, 1/16, 1/32 of a beat.
    - `punch pads`: while held, that stem's effect macro is punched in.
    - `granular`: the whole mix in grains, and the layer a song's wash is played from.

    Stem stabs and key pads exist in the set format but are not finished: they play chords, and
    the page does not offer them.

**Only for granular: the wash and baked speeds**

12. In the **wash** plate, under "2 · what goes in", set how much of each stem goes into the
    wash. Click the plate's **play** to hear it and move the wash fader. The **preset** menu has
    `default`, `deep` and `ring + color`.
13. Set **bake** to **on**. The page then sets function + track to granular for you and says
    "bake on: the set's function + track is now granular…". A baked wash only plays in a
    granular set, and the set must be uploaded too (step 19).
14. Optional, in the **song** plate under **baked speeds**: light a key (x 0.5, 0.67, 0.75,
    1.33, 1.5, 2) to store the whole song again at that speed step, as **tape-style** (pitch
    moves with the speed) or **pitch kept**. Each lit key takes room on the card; the line under
    the keys says how much. The steps left dark still work live, but the device may refuse one
    it has no room for.

**Preview and upload**

15. In the **song** plate, click **play**. You hear the song through the device's own engine, as
    it will be uploaded. The faders and keys on the picture work, and a refusal flashes there
    as it will on the device. **stop** ends it.
16. Read the **summary** plate: it says what the song and the set will play and what the device
    will refuse.
17. In the **upload** plate, type a **title** and an **artist**.
18. First upload on this SP-1 only: the page warns "the first upload overwrites the stock album
    area for good." Tick **i understand: overwrite the stock album area**. Then click
    **upload to sp-1ll** and wait. It worked when the line says `uploaded "<your title>"` with
    its size and the song appears under **sp-1ll on the device**. "upload stopped: …": check the
    cable, connect again and upload again.
19. In the **performance** drawer, plate **set list**: pick your song in the menu, click
    **add song**, then click **upload set**. It worked when the line says "set uploaded (…):
    sp-1ll reads it at its next start." Without a set, songs play in the order they were stored
    and Function + Track plays chords.

**Start sp-1ll**

20. Go back to the [device page](https://dxnmantra.github.io/sp-1ral/device/) (close the studio
    tab first), click **connect installer…**, click slot 1, click **start** and, in the
    dialog, **start slot 1**. The SP-1 restarts into sp-1ll and the first song loads.
21. Later, without a computer: with the SP-1 off, hold **Function + Play** while powering on.
    The launcher menu shows the filled slots dimly lit and the selected one blinking fast.
    Track 1-4 are slots 0-3 of the page. Press **Track 2** for slot 1 (if a Play LED is the one
    blinking, press **Play** once to get back to the Track row), then press **Function**
    briefly. The same way, Track 1 then Function starts the installer in slot 0.

**Play**

- **Play**: start. While the song plays, Play makes a one-beat loop; press it again to let go.
- **Faders**: the volume of each stem.
- **Track 1-4** tap: cut that stem, tap again to bring it back. Hold: cut only while held.
- **vol+ / vol-**: master volume.
- **Function + a fader**: that stem's effect macro. In a granular set, Function + fader 2 is
  the wash's level.
- **Function + Track 1-4**: what you chose in step 11.
- **Function + Play held 1 s**: stop.
- Everything flashes twice: the device refused what you asked. Nothing changed.

**Back to the launcher menu from sp-1ll:** stop first (Function + Play held 1 s), then hold
**Track 1 + Track 4** for 1.2 s and let go. While the song plays this gesture does nothing.
To power off: while stopped, hold **Function** for 3 s, then 1 s more.

Everything else (loops, mix-ins, scenes, jams, every key combination) is in the page's
[help](https://dxnmantra.github.io/sp-1ral/sp-1ll/help.html)
([source](tools/web/sp-1ll/help.html)) and in [apps/sp-1ll/README.md](apps/sp-1ll/README.md#controls).
If the device is stuck: [the way out](apps/sp-1ll/README.md#way-out) and
[recovery](docs/GETTING-STARTED.md#7-recovery-back-to-the-te-bootloader).

## How it works (target design)

```
TE bootloader 0x00000  (untouched; entered from power-off: Track1+Track4+USB-C)
sp-1ral      0x20000  launcher: LED menu, image library, copy + verify + handoff
your app      0x30000  built with the sp-1ral SDK
image library          top of the 4 GB eMMC
```

Flash map, handoff, boot rules and on-device formats: [docs/CONTRACTS.md](docs/CONTRACTS.md).

## Repo layout

```
sp-1ral/
├── sprl.yaml             workspace manifest (Zephyr pinned)
├── apps/
│   ├── template/         minimal SDK app (copy this to start)
│   ├── installer/        receives packed apps over USB into the image library
│   ├── sp-1ll/           stem player with effects, jams and a baked wash (engine/, render/, src/)
│   ├── engine/           runs Lua mods
│   ├── midi/ sp66/ wakes/  ports of community firmwares
│   ├── emmcbench/        card read-rate bench
│   └── spike/            hardware spike: day-1 read-only probes for a real unit
├── launcher/             the launcher firmware (0x20000)
├── sdk/                  Zephyr module: board sp1, drivers, handoff + safety kit
├── tools/                host tools (sprl_*.py), tools/web (studio pages), tools/desktop (window shell)
├── emu/                  full-chip emulation of the launcher and apps (Renode)
├── tests/sim/            native_sim builds driven from Python
├── mods/examples/        Lua mods
├── zephyr/module.yml     makes this repo a Zephyr module
├── docs/
│   ├── GETTING-STARTED.md  first flash, menu, recovery   ← start here
│   ├── SAFETY.md         hard device-safety rules   ← read before flashing
│   ├── CONTRACTS.md      flash/eMMC maps, handoff, formats (the ABI)
│   ├── MOD-API.md        Lua mod API
│   ├── CLI.md            every sprl command (generated)
│   └── tutorials/        first app, first mod, driving it from an agent
├── scripts/setup.sh      one-time toolchain setup (no sudo)
├── scripts/sprl          workspace + build front end (sprl build, sprl update)
└── .github/workflows/    CI: builds every app
```

Contracts shared by all of these: [docs/CONTRACTS.md](docs/CONTRACTS.md).

## Setup

Needs: `git`, `cmake`, `ninja`, `uv`, `curl`, `wget`, `xz`. Linux x86_64. Downloads about
300 MB. `setup.sh` checks for all of them first (Debian/Ubuntu:
`sudo apt-get install git cmake ninja-build curl wget xz-utils`, plus
[uv](https://docs.astral.sh/uv/)). `node` is optional: it runs the tools' JS cross-check.

```sh
mkdir sp-1 && cd sp-1                      # workspace = parent of this repo
git clone <this repo> sp-1ral
sp-1ral/scripts/setup.sh                  # venv + sprl update + Zephyr SDK
source .venv/bin/activate
```

Resulting workspace:

```
sp-1/
├── .venv/  .west/
├── sp-1ral/           this repo
├── zephyr/             v4.5.0
└── modules/            hal_nordic, cmsis
~/zephyr-sdk-1.0.1/     arm toolchain + host tools
```

## Build

```sh
sprl build -p always -b sp1 -d build/launcher sp-1ral/launcher                          # 0x20000
sprl build -p always -b sp1 -d build/template sp-1ral/apps/template                     # app, 0x30000
sprl build -p always -b sp1 -S sp1-standalone -d build/template-sa sp-1ral/apps/template # no launcher, 0x20000
sprl build -p always -b sp1 -S sp1-standalone -d build/spike sp-1ral/apps/spike            # spike, 0x20000
# -> build/<dir>/zephyr/zephyr.bin
```

0x20000 images (launcher, standalone apps, spike) are flashed through the TE bootloader with the
firmware utility at solderless.engineering, or `tools/te_flash.py` (run on one SP-1)
(enter the bootloader first: device unplugged and off, hold Track1+Track4, plug in USB-C, keep
holding until the Track 1 LED lights). 0x30000 apps are packed with `tools/sprl_pack.py` and
pushed into the library by the installer (`apps/installer`, GETTING-STARTED 5b). See [tools/README.md](tools/README.md) and each
`apps/*/README.md`.

### Run on the host (virtual SP-1)

```sh
sprl build -b native_sim/native/64 -S sp1-sim -d build/template-sim sp-1ral/apps/template
build/template-sim/zephyr/zephyr.exe --no-rt     # LEDs/keys over the bridge, CONTRACTS §7
```

A model, not the hardware: no timing, power, codec or real eMMC behavior. The test harness is
`tests/sim/simlib.py` (`sh tests/sim/run.sh`). Full-chip emulation of the launcher (Renode):
`scripts/setup.sh --emu`, then `emu/gate.sh` (see `emu/README.md`).

### `sprl` commands

`sprl new <name>` (copy the template) · `sprl run [app]` (build for the sim, preview on
http://127.0.0.1:8765/; a model, not hardware; never opens a browser) · `sprl web` (device page
on http://127.0.0.1:8766/device/: flash through the TE bootloader, spike day-1 tests; never
opens a browser) · `sprl install
<app|.sprl>` (dry run unless `--yes`) · `sprl log|dump|doctor|stats` (debug kit, CONTRACTS §8;
the template has `CONFIG_SPRL_DEBUG=y`, set it to n for a release: +22 KB flash) ·
`sprl test record|run` (traces, `tests/sim/traces/README.md`) · `sprl mod pack|check` ·
`sprl te-flash <bin>` (dry run unless `--confirm ERASE`). Every command, its flags, effect and
exit codes: [docs/CLI.md](docs/CLI.md) (generated; `sprl help <cmd>` prints the same).

### Studio, palette, agents

`sprl studio` opens the device page, editors, catalog, preview and agent window in one desktop
window (`--page` picks one). Every page has a command palette (Ctrl+Shift+P or F1) over the same
command registry as the CLI: [tools/web/assets/palette/README.md](tools/web/assets/palette/README.md).
`sprl agent mcp` serves that registry to agent hosts over MCP: dry runs by default, device writes
only when you approve them, flashing only when a human types ERASE. Start with
[docs/tutorials/agent.md](docs/tutorials/agent.md).

### Mods

`apps/engine` runs Lua mods (`.sprlmod`, CONTRACTS §9) with per-tick budgets; examples in
`mods/examples/`, tools in `tools/sprl_mod.py`; `tools/sprl_install.py mod push` puts one into a
device's mod slot. Not yet run on hardware. Mods are trusted content until memory
isolation is proven on hardware.

New device? [docs/GETTING-STARTED.md](docs/GETTING-STARTED.md): launcher + first app as one bundle, flashed in one go.

## How to develop in this repo

Everything below runs from the workspace root (`sp-1/`, the parent of this repo) with the venv
active, unless a line starts with `cd`. No device is needed for any of it.

### 1. One-time setup

Follow [Setup](#setup). Beyond what `setup.sh` checks, the tests want:

| Tool | Used by |
|---|---|
| `cc` (gcc or clang, with the address and undefined sanitizers) | host C tests: launcher, installer core, app store, the sp-1ll engine |
| `clang` with the `wasm32` target, and `wasm-ld` | `apps/sp-1ll/render/build.sh` (the studio's `render.wasm`) |
| `node` | every `tools/web/test/*.mjs`, `tools/desktop/test/run.mjs` |
| Chrome or Chromium on `PATH` | the `*-browser.mjs` tests; always headless, no window opens. Without one they print `skip` and pass (they fail under `CI=true`), so check for that line |
| `scripts/setup.sh --emu` (Renode) | `emu/gate.sh`, `emu/gate-apps.py` |

### 2. Where things are

| You want to change | Look in | Its tests |
|---|---|---|
| The launcher | `launcher/` | `bash sp-1ral/launcher/tests/run.sh`, then `emu/gate.sh` |
| What every app shares (board, drivers, handoff, safety kit, app store) | `sdk/` | `sh sp-1ral/sdk/lib/sprl/tests/run.sh`, `sh sp-1ral/sdk/lib/sprl/debug/tests/run.sh` |
| An app's firmware glue (keys, LEDs, card, USB) | `apps/<app>/src/` | `sh sp-1ral/tests/sim/run.sh` |
| sp-1ll's sound and controls | `apps/sp-1ll/engine/` (plain C, no Zephyr: `engine.c` controls and voices, `fx.c` effects, `wash.c` the baked wash, `chord.c`, `tune.c`, `song.c`, `adpcm.c`) | `sh sp-1ral/apps/sp-1ll/engine/tests/run.sh` |
| The same engine as the studio runs it | `apps/sp-1ll/render/` (builds `tools/web/sp-1ll/render.wasm`) | `node sp-1ral/tools/web/test/sp-1ll.mjs` |
| The sp-1ll studio page | `tools/web/sp-1ll/` (`page.mjs` wires the plates; one `.mjs` a plate or a format) | `node sp-1ral/tools/web/test/sp-1ll.mjs` (no browser), `sp-1ll-browser.mjs` (headless), `help.mjs` (the help page's links) |
| Host tools | `tools/sprl_*.py` | `.venv/bin/python -m unittest discover sp-1ral/tools/tests` |
| An on-device or on-card format | `docs/CONTRACTS.md` first, then both writers (the Python tool and the page's `.mjs`), then the reader in C | the tests of all three; the packers must produce equal bytes |
| A `sprl` command | `scripts/sprl_cmds/commands.py` and its entry in `scripts/sprl-commands.yml`; `tools/sprl_commands.py` is the registry the palette and `docs/CLI.md` come from | `.venv/bin/python -m unittest discover sp-1ral/tools/tests`, `node sp-1ral/tools/web/test/palette.mjs` |

### 3. The loop for a change

1. Read `docs/SAFETY.md` if the change is firmware, and `docs/CONTRACTS.md` if it touches a format,
   the flash map or the handoff.
2. Write the test first where you can; a bug fix comes with a test that fails without it.
3. Run the narrowest test from the table while you work, the full list in step 5 before you commit.
4. Changed anything under `apps/sp-1ll/engine/` or `apps/sp-1ll/render/`? The studio runs that code
   as a committed binary, so rebuild it and commit it with the change:

   ```sh
   sh sp-1ral/apps/sp-1ll/render/build.sh /tmp/r        # an output dir is required for the next line
   cp /tmp/r/render.wasm sp-1ral/tools/web/sp-1ll/render.wasm
   ```

   Without an output directory `build.sh` builds into a temp dir and the committed file stays old;
   the page then runs the old engine and the tests compare against it.
5. Before a commit that others will pull, run what CI runs (`.github/workflows/build.yml` is the
   list of record; this is it at the time of writing):

   ```sh
   # firmware: every app must still build, with no warnings
   for a in installer template midi sp66 wakes emmcbench sp-1ll; do
     sprl build -p always -b sp1 -d build/$a sp-1ral/apps/$a
   done
   sprl build -p always -b sp1 -d build/launcher sp-1ral/launcher
   sprl build -p always -b sp1 -S sp1-standalone -d build/template-sa sp-1ral/apps/template
   sprl build -p always -b sp1 -S sp1-standalone -d build/spike sp-1ral/apps/spike
   # host
   bash sp-1ral/launcher/tests/run.sh
   sh sp-1ral/apps/installer/tests/run.sh
   sh sp-1ral/sdk/lib/sprl/tests/run.sh
   sh sp-1ral/apps/sp-1ll/engine/tests/run.sh
   .venv/bin/python -m unittest discover sp-1ral/tools/tests
   # sim
   sh sp-1ral/tests/sim/run.sh
   sh sp-1ral/tests/sim/run_engine.sh
   sh sp-1ral/sdk/lib/sprl/debug/tests/run.sh
   python -m unittest discover -s sp-1ral/tools/tests -p test_sprl_cmds.py
   bash sp-1ral/docs/tutorials/check.sh
   # pages
   node sp-1ral/tools/web/test/run.mjs             # needs build/midi or build/template from above
   node sp-1ral/tools/web/test/palette.mjs
   node sp-1ral/tools/web/test/editors-browser.mjs
   node sp-1ral/tools/web/test/sp-1ll.mjs
   node sp-1ral/tools/web/test/sp-1ll-browser.mjs
   node sp-1ral/tools/web/test/help.mjs
   node sp-1ral/tools/web/test/flight.mjs
   node sp-1ral/tools/desktop/test/run.mjs
   ```

   The browser tests start their own headless browser and a fake card in the temp directory; if
   they time out on uploads, check that the temp directory has room (`TMPDIR` moves it).

### 4. Trying a change without a device

- A firmware: `sprl run <app>` builds it for the host and serves a preview (a model: no timing,
  power, codec or real card).
- The sp-1ll studio: serve `tools/web` over HTTP and open `sp-1ll/index.html`:
  `python3 -m http.server -b 127.0.0.1 -d sp-1ral/tools/web 8765`. Its preview and wash audition
  run the real engine (`render.wasm`), so what you hear is the device's arithmetic.
- The launcher and the way out of every app, on the real image, in the emulator: `emu/README.md`.

### 5. Before a build goes onto a real device

Flashing a 0x20000 image wipes the stock firmware for good, and there is no reset pin: an app that
hangs while it still feeds the watchdog leaves a unit that must be opened. So:

- run `emu/gate-apps.py` on the exact image you will install; it holds Function and checks that
  the watchdog brings the launcher back;
- install through the launcher's library (`sprl install`), not over the launcher, whenever the
  change is an app;
- write down what you flashed and what happened; hardware reports are the most useful issue.

### 6. Conventions

- C: Zephyr style, tabs, no new warnings (`-Werror` on the host builds). The sp-1ll engine is
  deterministic by test: same events in, same samples out, on the host, in wasm and on the device.
- Comments say what the code is for and what a constant was measured as; commit messages say what
  changed for the player first, then tests.
- American spelling. Page text is lowercase; the pages use the studio's own parts
  (`tools/web/sp-1ll/panel.mjs`, `rack.css`), no native selects or file inputs.
- Generated files are committed with their source: `docs/CLI.md`, `tools/web/sp-1ll/render.wasm`.

More on PRs and coverage: [CONTRIBUTING.md](CONTRIBUTING.md).

## Credits

See [Attribution](#sp-1ral) at the top of this file.

This project is not affiliated with or endorsed by Teenage Engineering; product names are used
only to identify the device.

## License

Apache-2.0. See [LICENSE](LICENSE). Third-party notices (sp1-midi, MIT): [sdk/THIRD_PARTY.md](sdk/THIRD_PARTY.md).
Exception: `tools/web/assets/render/` (the device images and clips) is all rights reserved, under its own
[LICENSE](tools/web/assets/render/LICENSE), not Apache-2.0.

The renders come from a 3D shader kept separately under a noncommercial license, only so nobody
else makes money off it. Open to moving it to Apache-2.0 like the rest.

idgaf about being attributed to this codebase use it as you will

Contributing: [CONTRIBUTING.md](CONTRIBUTING.md).
