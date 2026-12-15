# sp-1ral

Open-source multi-firmware launcher + SDK for the Teenage Engineering SP-1 stem player.

Keep several custom firmwares on the device and switch between them with the buttons, without a
PC. Firmware authors build against one SDK that hands them the hardware ready to use and keeps the
device recoverable.

> **Status: pre-hardware.** Launcher, SDK, tools and spike are built; host tests pass. Nothing has run on a
> device yet. See [docs/ROADMAP.md](docs/ROADMAP.md).

> **Warning:** flashing any custom firmware permanently replaces the stock TE firmware. No public
> stock binary exists to put it back. Don't experiment on an SP-1 you can't afford to lose.

## How it works (target design)

```
TE bootloader 0x00000  (untouched; Track1+Track4+USB-C recovery)
sp-1ral      0x20000  launcher: LED menu, image library, copy + verify + handoff
your app      0x30000  built with the sp-1ral SDK
image library          top of the 4 GB eMMC
```

Full design: [docs/DESIGN.md](docs/DESIGN.md). Decisions and why: [docs/DECISIONS.md](docs/DECISIONS.md).

## Repo layout

```
sp-1ral/
├── sprl.yaml             workspace manifest (Zephyr pinned)
├── apps/
│   ├── spike/            hardware spike: answers design questions S1-S4
│   └── template/         minimal SDK app (copy this to start)
├── launcher/             the launcher firmware (0x20000)
├── sdk/                  Zephyr module: board sp1, drivers, handoff + safety kit
├── tools/                host: sprl_pack.py (image packer), te_flash.py (fallback flasher)
├── zephyr/module.yml     makes this repo a Zephyr module
├── docs/
│   ├── ROADMAP.md        milestones, status, next actions   ← start here
│   ├── DESIGN.md         architecture, flash/eMMC maps, open spikes
│   ├── DECISIONS.md      decision log (append-only)
│   ├── SAFETY.md         hard device-safety rules   ← read before flashing
│   ├── HARDWARE-LOG.md   what ran on which unit, raw results
│   └── reference/        snapshots of external material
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
(enter the bootloader first: hold Track1+Track4, plug in USB-C, wait for the Track 1 LED).
0x30000 apps are packed with `tools/sprl_pack.py` for the launcher; there is no way to install
them into the library yet (ROADMAP M3/M5). See [tools/README.md](tools/README.md) and each
`apps/*/README.md`.

### Run on the host (virtual SP-1)

```sh
sprl build -b native_sim/native/64 -S sp1-sim -d build/template-sim sp-1ral/apps/template
build/template-sim/zephyr/zephyr.exe --no-rt     # LEDs/keys over the bridge, CONTRACTS §7
```

A model, not the hardware: no timing, power, codec or real eMMC behaviour. The test harness is
`tests/sim/simlib.py` (`sh tests/sim/run.sh`). Full-chip emulation of the launcher (Renode):
`scripts/setup.sh --emu`, then `emu/gate.sh` (see `emu/README.md`).

### `sprl` commands

`sprl new <name>` (copy the template) · `sprl run [app]` (build for the sim, preview on
http://127.0.0.1:8765/; a model, not hardware; never opens a browser) · `sprl web` (device page
on http://127.0.0.1:8766/device/: flash through the TE bootloader, spike day-1 tests; never
opens a browser) · `sprl install
<app|.sprl>` (dry run unless `--yes`) · `sprl log|dump|doctor|stats` (debug kit, CONTRACTS §8;
the template has `CONFIG_SPRL_DEBUG=y`, set it to n for a release: +22 KB flash) ·
`sprl test record|run` (traces, `tests/sim/traces/README.md`) · `sprl mod pack|check`.

### Mods

`apps/engine` runs Lua mods (`.sprlmod`, CONTRACTS §9) with per-tick budgets; examples in
`mods/examples/`, tools in `tools/sprl_mod.py`. Mods are trusted content until memory
isolation is proven on hardware (docs/SDK-PLAN.md P6).

New device? [docs/GETTING-STARTED.md](docs/GETTING-STARTED.md): launcher + first app as one bundle, flashed in one go (untested on hardware).

Tests: `bash launcher/tests/run.sh` and `../.venv/bin/python -m unittest discover tools/tests`.

## Credits

Built on community reverse engineering: TimK (SP-1-dev wiki, pin map), ericlewis (sp1-midi
board files, audio/storage reference code), the solderless.engineering authors, chattock
(tape looper), and the Lines/Discord community.

This project is not affiliated with or endorsed by Teenage Engineering; product names are used
only to identify the device.

## License

Apache-2.0. See [LICENSE](LICENSE). Third-party notices (sp1-midi, MIT): [sdk/THIRD_PARTY.md](sdk/THIRD_PARTY.md).
