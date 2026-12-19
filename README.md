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
| **the STEM TAPE makers** — [STEM TAPE](https://stemtape.com) | inspiration for `apps/sp-1ll`: the stem player as a performance instrument (no code used) | 🙏 inspiration |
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
> (flashed from the studio), eMMC library pushes and installs from the menu. Never run on
> hardware: the template, the mod engine and mods, `apps/sp66`, `apps/wakes`, `apps/sp-1ll`, and `apps/midi` since its SAADC
> fix (an earlier build froze a device).
> The Python clients `te_flash.py` and `sprl_install.py` have not been used against a device.

> **Warning:** flashing any custom firmware permanently replaces the stock TE firmware. No public
> stock binary exists to put it back. Don't experiment on an SP-1 you can't afford to lose.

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
│   ├── spike/            hardware spike: day-1 read-only probes for a real unit
│   └── template/         minimal SDK app (copy this to start)
├── launcher/             the launcher firmware (0x20000)
├── sdk/                  Zephyr module: board sp1, drivers, handoff + safety kit
├── tools/                host: sprl_pack.py (image packer), te_flash.py (fallback flasher)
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
firmware utility at solderless.engineering, or `tools/te_flash.py` as an untested fallback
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

Tests: `bash launcher/tests/run.sh` and `../.venv/bin/python -m unittest discover tools/tests`.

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
