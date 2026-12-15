# Tutorial: your first app

From an empty app to a run on the virtual SP-1 and an install dry run. Nothing here touches a
device. `docs/tutorials/check.sh` runs every `sh` block below verbatim in CI.

You need the workspace from docs/GETTING-STARTED.md §1 (`sp-1ral/scripts/setup.sh`). Work in
the workspace root, the directory that holds `sp-1ral/`, `zephyr/` and `.venv/`.

## 1. Create the app

```sh
source .venv/bin/activate
sprl new hello
```

This copies `sp-1ral/apps/template` to `sp-1ral/apps/hello`: a `main.c` that blinks Play 1
(100 ms on, 900 ms off) with the safety kit on (watchdog fed, fault -> reboot, Function held
3 s -> power off, Track 1 + Track 4 held -> back to the launcher).

## 2. Run it on the virtual SP-1

```sh
sprl run sp-1ral/apps/hello --headless
```

This builds the app for `native_sim/native/64 -S sp1-sim` into `build/hello-sim` and starts it.
`--headless` prints the bridge lines (docs/CONTRACTS.md §7), for example:

```text
{"hello": "sprl-sim", "proto": 1}
{"t": 0, "wdt": 1}
{"t": 0, "led": "play_1", "pulse": 2048, "period": 16384}
{"t": 110, "led": "play_1", "pulse": 0, "period": 16384}
```

`led` lines are PWM changes (duty = pulse / period), `t` is sim time in ms. The terminal also
prints `preview: http://127.0.0.1:8765/`: open that page yourself to see the face and press
keys (`1`-`4` tracks, Space play, `F` Function). Nothing opens a browser for you. Ctrl-C stops
the sim. The sim is a model, not hardware: no timing, power, audio or LED colour.

Edit `sp-1ral/apps/hello/src/main.c` (for example the blink period) and run the same command
again; it rebuilds what changed.

## 3. Install, as a dry run

```sh
sprl install sp-1ral/apps/hello
```

This builds the app for `sp1` (linked at 0x30000, the launcher's app slot) into `build/hello`,
packs `build/hello/hello.sprl` and prints what it **would** write:

```text
dry run: would write .../build/hello/hello.sprl (hello 0.1, ... B image) -> library slot 1, replacing whatever that slot holds.
Nothing was sent to any device. Rerun with --yes to install.
```

`sprl install` never opens a port without `--yes`. With `--yes` it writes to an SP-1 running
the installer app over USB, which needs the launcher on the device first. Flashing the
launcher wipes the stock Teenage Engineering firmware for good: read docs/SAFETY.md and
docs/GETTING-STARTED.md before you do.

Next: docs/tutorials/first-mod.md.
