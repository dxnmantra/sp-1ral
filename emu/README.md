# emu: Renode gate spike

Runs the real launcher image (linked at 0x20000) on Renode's stock nRF52840 model, behind a
2-word vector stub at 0x0, with GDB. Headless only.

| File | What |
|---|---|
| `sp1.repl` | Renode's `platforms/cpus/nrf52840.repl`, init replaced so nothing is downloaded at run time |
| `sp1.resc` | load stub + ELF, peripheral access logging, GDB server on :3333 |
| `mkstub.py` | writes the stub: initial SP + reset vector copied from `zephyr.bin` |
| `gate.gdb` | batch GDB script: `main`, first LED write, post-scan menu loop |
| `sp1_periph.cs` | register models: CLOCK/POWER (RESETREAS, GPREGRET2 kept over reset), WDT (DOG reset), PWM, SAADC (per-AIN mV), USBD stub, I2S TX in target mode (a block per MAXCNT frames at 48 kHz, no audio) |
| `sp1x.repl` | `sp1.repl` with those models in place of Renode's CLOCK, WDT and I2S (Renode's has no target mode) |
| `sp1x.resc` | launcher ELF at 0x20000 + app image at 0x30000; the TE bootloader's ~5 s WDT on every reset |
| `gate-apps.py` | app gate: scripted input and fault injection, pass/fail per case |

## Install (once, no sudo)

`$WS` = the workspace root (the repo's parent). Renode 1.17.1 portable for Linux x86_64
(bundles its .NET runtime):

```sh
mkdir -p $WS/tools/renode && cd $WS/tools/renode
curl -LO https://github.com/renode/renode/releases/download/v1.17.1/renode-1.17.1.linux-portable.tar.gz
echo "ac94177678f0ad8f76f0a95bb1b8ad666b448d9a71545b1a06c80b3a847f8d9c  renode-1.17.1.linux-portable.tar.gz" | sha256sum -c
tar xzf renode-1.17.1.linux-portable.tar.gz    # -> renode_1.17.1-portable/
```

## Run the gate

```sh
emu/gate.sh                      # image from $WS/build/wp3-launcher (or pass a build dir)
```

`gate.sh` writes the stub, starts Renode headless in its own process group, waits up to 60 s
for the GDB port 3333, runs `emu/gate.gdb` in batch mode (120 s limit), then kills Renode and
its runtime. GDB comes from `${ZEPHYR_SDK_INSTALL_DIR:-$HOME/zephyr-sdk-1.0.1}`; override the
Renode binary with `RENODE=...`. Logs: `$WS/build/wp3-emu/{gdb,renode}.log`.
Build the image first if needed: `west build -p always -b sp1 -d build/wp3-launcher sp-1ral/launcher` (from `$WS`).

PASS: exit 0, and the printed lines show `Breakpoint 1, main ()`, then `leds_show (... sel=255 ...)`
(called from `menu()`) and `leds_show (... sel=0 ...)` (menu loop), and a non-zero PWM2/PWM3
access count.

`renode.log` is ~80 MB: gpio0 logging records the eMMC bit-bang. Drop the `gpio0` line in
`sp1.resc` for a quiet run. Interactive: run the Renode line from `gate.sh` without `-P -1`
and with `--console` to get the monitor on the terminal; then `start`, `pause`, `cpu PC`, `quit`.

## App gate

Launcher at 0x20000 + an app at 0x30000 on the `sp1x` models, monitor only (no GDB),
headless, cases in parallel. Build the ten images first (from `$WS`):

```sh
for a in launcher apps/installer apps/midi apps/template apps/engine apps/sp66 apps/wakes apps/emmcbench apps/sp-1ll; do
  sprl build -p always -b sp1 -d build/gate-$(basename $a) sp-1ral/$a
done
# r-sp-1ll: + a stand-in vol pair level (test only, the real one is not measured yet)
sprl build -p always -b sp1 -S sprl-volpair-test -d build/gate-sp-1ll-rk sp-1ral/apps/sp-1ll
sp-1ral/emu/gate-apps.py                 # or: gate-apps.py <prefix> [-c CASE ...] [-j JOBS]
```

Exit 0 = every case passed. One line per case, logs in `$WS/build/emu-gate/<case>.{resc,log}`.
Times are virtual.

| Case | Input / fault | Pass |
|---|---|---|
| `a-midi`, `a-installer`, `a-template`, `a-engine`, `a-sp66`, `a-wakes`, `a-emmcbench`, `a-sp-1ll` | `adc StartedImmediate true` (STARTED in the same bus write as START), 60 s of Track ladder and fader chatter; midi also Function taps and MIDI forced ready; sp66, wakes and sp-1ll also Function taps and rocker presses | no WDT reset, SAADC conversions grow every second, keys reach `input_report` in every 10 s window; sp66: audio running (stage 5), >= 5000 fader scans, >= 40000 audio blocks; wakes: >= 25000 I2S blocks (`i2s Blocks`); sp-1ll: >= 25000 audio blocks, status 0 |
| `a-launcher` | same knob from power-on, no app, Track and rocker presses in the menu | same, and the launcher stays in its menu |
| `c-midi`, `c-template`, `c-engine`, `c-sp66`, `c-wakes`, `c-emmcbench`, `c-sp-1ll` | `adc DropEnd true`: a conversion never ends, the system workqueue stalls in adc-keys | WDT (DOG) reset <= 8 s later; the launcher sees DOG and stays in its menu (no relaunch, no second WDT reset) |
| `cfn-midi`, `cfn-template`, `cfn-sp66`, `cfn-wakes`, `cfn-emmcbench`, `cfn-sp-1ll` | same, Function held from the start of the stall | DOG reset <= 14 s later |
| `d-midi`, `d-sp66`, `d-wakes`, `d-emmcbench`, `d-sp-1ll` | healthy, 60 s of light input | no reset (wakes: and >= 25000 I2S blocks; sp-1ll: >= 25000 audio blocks) |
| `e-sp66`, `e-wakes`, `e-emmcbench`, `e-sp-1ll` | Track1+Track4 held 2 s, then released | exit (GPREGRET2 <- 0x5A) <= 0.5 s after the release (the exit hook got the audio teardown, not its 1 s timeout), launcher menu, no WDT timeout |
| `p-sp66`, `p-wakes`, `p-emmcbench`, `p-sp-1ll` | Function held 2.5 s (sp66 shuts down at 1.8 s; wakes: 5 s, its hold is 3 s + a 1.3 s animation; emmcbench: 4 s, the kit's 3 s hold; sp-1ll: 5 s, 3 s + a 1 s animation while stopped), then released | SYSTEM_OFF, no WDT timeout |
| `g-sp-1ll` | Play (start), Track1+Track4 held 2 s while playing; then Function + Play held 1.2 s (stop), Track1+Track4 held 2 s | no exit during the first hold (the exit is gated while playing); exit <= 0.5 s after the second release; no WDT timeout |
| `s-sp-1ll` | Play (start), then the I2S frame clock stops for good (`i2s Stalled true`: no TXPTRUPD, a STOP never sees STOPPED); 2 s later Function + Play held 1.2 s (stop), Track1+Track4 held 2 s | exit <= 0.5 s after the release; no WDT timeout (the stream is down: the engine runs on, the exit is open) |
| `r-sp-1ll` | `gate-sp-1ll-rk` image; Play, then vol+ & vol- held 2.2 s (AIN1 at the stand-in pair level, 2600 mV) | restart: GPREGRET2 <- 0x00 <= 0.5 s after the release, the launcher relaunches the app (0x5B), no WDT timeout |
| `h-sp-1ll` | Play, then Function held alone (a live app: nothing stalls) | dead-man: DOG reset 34 to 36.5 s after Function went down (30 s + the ~5 s WDT); the launcher sees DOG and stays in its menu |
| `hk-sp-1ll` | the same hold, Track 2 tapped every 10 s (each press defers the dead-man) | no reset before 124 s; DOG reset by 126.5 s (the 120 s cap that no press moves); launcher menu |
| `b-sp-1ll` | Play, then the kit's console polls are answered with the boot line for slot 0 (a hook on `cdc_acm_poll_in`, one byte a call: the model has no USB host) | BOOT_SLOT 0: GPREGRET2 <- 0x80 <= 1 s after, no WDT timeout, the launcher stays (no card, no relaunch) |

The model has no codecs: in the sp66 cases `sp1_codecs_start()` returns 0 at once (a CPU hook),
and the `Sp1I2s` model takes the audio blocks, so the audio loop, the fader scans and the
exit/power-off teardown run without sound. Wakes needs no hook: its codec setup stops at the
first unanswered transfer on the empty I2C bus and its audio thread streams to `Sp1I2s` regardless, as
upstream does with a codec that does not answer. sp-1ll runs unhooked the same way.

There is no eMMC model: the installer runs without a card (INFO answers, the rest says no
card), and the engine finds no mods and shows an empty menu, so the engine cases cover its
loop, input, WDT channel and stall path, not mod loading or the store. emmcbench's init fails
(no card), so its cases cover the no-card loop and its exit and power-off hooks, not the bench.
sp-1ll finds no song (no card): its clock, controls, exit gate and silent audio stream run,
not the playback. Those are checked on
`native_sim` (`tests/sim/run_engine.sh`) and in the installer host tests.

Model knobs (Renode monitor): `adc StartedImmediate`, `adc DropEnd`, `adc SetMv <ain> <mV>`,
`pwm2 DropStopped` (fault: a running PWM never raises STOPPED), `gpio0 OnGPIO 27 false|true`
(Function down/up), counters `wdt Feeds|Timeouts`, `adc Conversions`, `clock ResetReas`. Reset
and WDT log lines carry the virtual time (`vt=`).
