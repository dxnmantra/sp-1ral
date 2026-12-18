# apps/wakes: Wakes on the sp-1ral SDK

A semimodular synthesizer for the SP-1 built from Mutable Instruments code: Plaits (the voice),
Marbles (the random sequencer) and Yarns (the MIDI translator). Port of
[Worldwave/Wakes](https://github.com/Worldwave/Wakes) at commit
`4956b79cc4465cc6a5e88346c35d03ea69e3f333` (v0.9.0 plus a README update). MIT license,
"Copyright (c) 2026 Adara Barami | Worldwave" (`LICENSE`, also in `sdk/THIRD_PARTY.md`).
Upstream's `NOTICE` and `LICENSES/` (Mutable Instruments, feldd, sp1-tape-looper, SP-1-dev,
sp1-midi, FatFs, Apache-2.0) are copied unchanged; `third_party/eurorack` (Plaits, Marbles,
stmlib, MIT, Emilie Gillet) and `third_party/feldd` (MIT, Benjamin Reece) are upstream's
vendored copies with their own READMEs. Every change to a copied file is marked `sp-1ral:`.

```sh
sprl build -p always -b sp1 -d build/wakes sp-1ral/apps/wakes                    # 0x30000, launcher
tools/sprl_pack.py pack build/wakes/zephyr/zephyr.bin -o wakes.sprl --name wakes --version 0.9.0-sprl.1 --icon 0b10100101
```

The build runs upstream's table generators (`tools/gen_*.py`, from `config/*.cnfg`) with the
workspace Python.

## Status

Version 0.9.0 (upstream's). **Not yet run on hardware.** Builds on Zephyr 4.5 with no compiler or CMake
warnings (the board devicetree's two unit-address notes are common to every `sp1` app), links at 0x30000 (449284 B of the 0xCD000 slot; RAM 189616 B). Packed as version
`0.9.0-sprl.1` (the PRST store). Passes the emulator
app gate (`emu/gate-apps.py`: `a-wakes`, `c-wakes`, `cfn-wakes`, `d-wakes`, `e-wakes`,
`p-wakes`). The emulator has no codecs and no audio output: it checks the audio thread's I2S
stream, the control loop, keys, the exits and the WDT paths, not the sound. It has no eMMC
either: Wakes runs there with PRST off (the card's ~1.5 s identify timeout at ON entry), so the
store's load and save paths are covered by the SDK's host and native_sim tests, not by the gate.

Controls: as upstream's manual (`docs/Wakes - Manual.pdf` upstream) at the commit above, except
as listed under "Behavior vs upstream". USB: 2fe3:5212, "Wakes", CDC-ACM console + MIDI 1.0.

## Files

| here | upstream | changes |
|---|---|---|
| `src/main.c` | `firmware/src/main.c` | see below |
| `src/sp1_power.c` | `firmware/src/sp1_power.c` | WDT feed, RESETREAS, Function pin, power-off, no STANDBY (below) |
| `src/sp1_controls.c` | `firmware/src/sp1_controls.c` | keys from adc-keys, channels by name, setup retried (below) |
| `src/sp1_led.c` | `firmware/src/sp1_led.c` | `sprl_led_set()` on the board's pwm-leds, no `device_init()` |
| `src/sp1_batt.c` | `firmware/src/sp1_batt.c` | channel by name; setup retried while adc-keys converts |
| `src/sp1_audio.c` | `firmware/src/sp1_audio.c` | `I2S_OPT_*_TARGET` (the Zephyr 4.5 names of `_SLAVE`) |
| `src/*` (the rest) | `firmware/src/*` | none |
| `CMakeLists.txt` | `firmware/CMakeLists.txt` | paths (`../config` etc. -> `config` etc.); eMMC and USB audio sources dropped; `sp1_plaits` made with `add_library()` instead of `zephyr_library_named()` (same library, no application-mode CMake warning) |
| `Kconfig` | `firmware/Kconfig` | `SP1_STORAGE`, `SP1_STORAGE_TEST`, `SP1_EMMC_VERIFY`, `SP1_FRESH`, `SP1_DRIVE`, `SP1_USB_AUDIO`, `SP1_USB_THREADS_BELOW_AUDIO` and the FatFs/MSC defaults removed; `SP1_USB_PID` 0x5212; `SP1_PRST_STORE` added (PRST on the app store) |
| `prj.conf` | `firmware/prj.conf` | `WATCHDOG`, `UDC_NRF_OUT_FAST`, `UDC_NRF_ISO_IN_FAST`, `CLOCK_CONTROL_NRF_K32SRC_SYNTH`, `KERNEL_BIN_NAME`, `RING_BUFFER` dropped; `SPRL_WDT_APP_FEED=y`, `SPRL_POWER_KEY=n` |
| `app.overlay` | `firmware/app.overlay` | battery and fader channels only, by the board's names; `adc_keys_transport` enabled |
| `third_party/feldd/patches/usb_midi1.patch` | same | one hunk added at the end: `usb_midi1_get_desc()` returns `const void *` (Zephyr 4.5 `usbd_class_api`) |
| `VERSION`, `config/`, `tools/gen_*.py`, `tools/apply_patch.py`, `third_party/eurorack/`, `third_party/feldd/` (rest) | same | none |
| `LICENSE`, `NOTICE`, `LICENSES/` | same | none |

Not copied: `src/sp1_emmc.[ch]`, `sp1_emmc_report.[ch]`, `sp1_store.[ch]`, `sp1_cnfg.c`,
`sp1_standby.[ch]`, `sp1_uac.[ch]`, `sp1_uac_tuning.h` (`sp1_cnfg.h` is kept: other files take
its types); `third_party/sp1-usb-audio/`; upstream's board (`stem_player`, the SDK's `sp1`
replaces it), `zephyr-patches/`, `west.yml`, `docs/`, `tools/ci/`, `tools/host-tests/`,
`tools/plaits-bench/`, `tools/vendor/`, `tools/console-log.py`, `.github/`, `README.md`.

## Dropped

- **The FAT32 volume on the eMMC**: the config files read from the drive
  (`WAKES/CNFG/*.cnfg`), the session logs (`WAKES/LOGS/`), drive mode (the eMMC as a USB drive)
  and the fresh image's formatter. The built-in config (`config/*.cnfg`, compiled in) is what
  every session uses. PRST presets are kept, on the SDK's app store instead of FAT files (see
  "eMMC" below). Why: see "eMMC" below.
- **USB audio out** and the USB fast paths: they need upstream's patch to Zephyr's nRF USB
  driver (`zephyr-patches/udc_nrf-fast-paths.patch`), which would change the driver for every
  sp-1ral app. MIDI is received on the stock driver's usbd thread (upstream measured ~110 us
  per message that way, against a few us in the interrupt). The USB product ID is upstream's
  console + MIDI one (0x5212), since the function set no longer has audio.
- **STANDBY** (plugged in and off: charge display, drive mode, "••" held 1.5 s to turn on).

Internal flash: upstream writes none (it declares page 0xFF000 and never writes it); nothing
here writes internal flash.

## eMMC

Upstream keeps one FAT32 partition from block 8192 to the end of the card, with its MBR at
block 0, and writes it three ways:

| writer | blocks | bound |
|---|---|---|
| FatFs (presets at shutdown, logs every 5 s while ON, config files, SESSION) | anywhere in `[8192, SEC_COUNT)` the volume's clusters, FATs and directories are | the card's end only |
| the fresh image's format (`f_mkfs`, label, MBR) | `[8192, SEC_COUNT)` and block 0 | the card's end only |
| drive mode (USB mass storage, host writes) | any block in `[0, SEC_COUNT)` | the card's end only |

That covers the stock album (from block 0, header in blocks 0..15), the mod area
(`lib_start - 16 MiB`) and the image library (`lib_start` = block 7,602,176, the last 64 MiB;
`docs/CONTRACTS.md` sections 4 and 9). The presets have no fixed address: they are files
wherever FatFs puts them. The volume is left out.

**PRST** (the four preset slots and the current slot) lives in the SDK's app store instead
(`sprl/store.h`, `docs/CONTRACTS.md` section 11): one 32 KiB window below the mod slots, picked
by the name `wakes`, which is the only part of the card Wakes can write (the store sets the
driver's write window to it). The record is upstream's files in one piece: the current slot
(`'1'..'4'`, upstream's `WAKES/PRST/SLOT`), then per slot a u16 length and the slot's `.prst`
text, unchanged (`sp1_prst.c`: format 2, field checks, ROTC defaults); about 8 KiB at most, the
store takes 15,872 bytes.

| when | what | bound |
|---|---|---|
| ON entry, before audio | card up, record read, the current slot applied | main, synchronous (upstream: the storage thread, main waiting up to 10 s); the driver feeds the WDT; no card ~1.5 s (CMD1 timeout) |
| no card or a read error | PRST off this session: the patch in memory, nothing saved, the key combinations do nothing (as upstream) | |
| empty, corrupt or another app's record | every slot at the ROTC defaults, PRST on (upstream: no `.prst` in a slot's folder) | |
| end of Wakes' shutdown (Function 3 s + animation, the save hook, as upstream) and the SDK's exit/power-off (Track1+Track4, the hooks) | the current slot gathered, the four slots written as one record, before the eMMC rail goes down | no block started after 400 ms (`SP1_PRST_SAVE_MS`; at most 18 blocks, milliseconds each on a healthy card), so at worst 400 ms + one block (1.5 s) inside `CONFIG_SPRL_HOOK_MAX_MS` (2 s, build-checked); a save cut short keeps the previous record |

## Behavior vs upstream

- **WDT.** Upstream reloaded all eight WDT reload registers (`sp1_wdt_feed()`, from every loop
  that can block, and before every codec I2C transfer) and tried `wdt_install_timeout()`. Now the
  SDK kit feeds the WDT only while its key path is alive, and `sp1_wdt_feed()` feeds the kit's
  app channel 0 (`sprl_wdt_feed()`, 4 s, `CONFIG_SPRL_WDT_APP_FEED`) from the same places. A
  stalled control loop or system workqueue resets the device into the launcher menu.
- **Faults.** Upstream's `k_sys_fatal_error_handler` (cold reboot, fault reason and PC kept in
  `__noinit` RAM, a double pulse of the track row and a banner line on the next boot) is gone;
  the kit's reboots and tells the launcher, which opens its menu instead of relaunching Wakes.
- **RESETREAS.** The kit reads and clears it before `main`; the banner's reset reason is
  `sprl_reset_reason()`.
- **Start.** Upstream required "••" (Function) held 1.5 s at a wake from off, powered off at a
  boot on battery without it, and went to STANDBY at a boot with USB plugged in. The launcher
  powers the device on and starts Wakes, which starts in ON. If Function is still held then, its
  shutdown gesture stays disarmed until Function is released, as upstream.
- **Keys.** Upstream read both key ladders (AIN0/AIN1) itself at gain 1/6, internal reference,
  against measured threshold tables (31 states on the Track ladder, 4 on the volume ladder). The
  board's adc-keys drivers own those inputs (the kit's Track1+Track4 exit reads AIN0), so Track
  1-4, Play, the rocker and the volume keys arrive as input events, then go through upstream's
  two-scan debounce and single-press rules unchanged. All four Track keys at once count as Play:
  on the ladder Play sits 3-8 mV above that chord (`sp1.dts`), and adc-keys may report either.
  The ladders are still read raw (at the board's settings) for the rail state that freezes the
  faders while a key sags the rail; idle reads 0 at either setting.
- **Faders while FFWD/RWD are held.** Upstream corrected the rail sag with the live ladder-1
  reading; that reading is on the board's scale now, so the correction uses upstream's measured
  value for the key held (FFWD 1216, RWD 403). The ladder-0-idle and before/after checks are
  unchanged.
- **Function and power-off.** Function is Wakes' shift key. Held 3 s with nothing else touched,
  Wakes runs its shutdown animation (1.3 s; releasing Function cancels) and then stops the audio,
  parks the codecs and calls `sprl_poweroff()`, which waits for Function to be released and
  powers down, USB plugged in or not (upstream: STANDBY while plugged in). The kit's plain 3 s
  long-press power-off is off (`CONFIG_SPRL_POWER_KEY=n`): it would fire while Function is held
  as a shift. The kit's dead-man is unchanged: **Function held 8 s, shift or not, restarts into
  the launcher** (up to ~13 s), so upstream's 30 s forced power-off never fires.
- **Track1+Track4.** The kit's exit gesture (default 1.2 s hold). Wakes ignores chords, so it
  does nothing else. `sprl_on_exit()` / `sprl_on_poweroff()` make the control loop stop the
  audio, put the codecs, amp, oscillator and eMMC rail down, re-enable charging and halt I2S
  (upstream's teardown before its power-off), after the PRST save (see "eMMC"), waiting up to
  `CONFIG_SPRL_HOOK_MAX_MS` (2 s); the gate's `e-wakes` measures the exit 0.04 s after release.
- **LEDs.** Written with `sprl_led_set()` (the kit's LED lock, the board's 1.024 ms period, the
  same 1024-step duty) instead of `pwm_set_cycles()`. Same gamma table and LED order. The kit's
  exit acknowledgment (all LEDs on) is drawn over by Wakes' display until the exit runs.
- **Pins the board owns.** No `device_init()` of PWM2/PWM3 (upstream's board deferred them;
  `sp1` starts them at boot), no writes to P1.10 (the button rail; the board's `btn_com_reg`
  drives it, and `sprl_poweroff()` leaves it on; upstream drove it low before SYSTEM_OFF), no reconfiguration of P0.27 (Function; the
  board's gpio-keys own it, Wakes reads its IN bit).
- Same as upstream: charging off while a USB host is attached in ON, on again at teardown; the
  codec setup and I2S target mode; Plaits, Marbles, the UI pages, the MIDI script, the console.

## Peripherals the TE bootloader already started

`docs/SAFETY.md`: don't re-initialize LFCLK/HFCLK, PWM2/3 or the SAADC unless verified on
hardware. Wakes against that rule:

| peripheral | upstream | here | verified on hardware |
|---|---|---|---|
| LFCLK/HFCLK | `CLOCK_CONTROL_NRF_K32SRC_SYNTH` (Kconfig, Zephyr 4.3); HFCLK requested by the USB and I2C drivers | LF source from the board's devicetree (`synth`) like every `sp1` app; same HFCLK requests | upstream ran on hardware with its own board |
| PWM2/PWM3 | Zephyr PWM driver init, deferred until the power-on hold, 1024-cycle period | Zephyr PWM driver init at boot (board `sp1`), 1024 us period | the boot-time init: no |
| SAADC | Zephyr SAADC driver init; ladders, faders and battery at gain 1/6, internal reference, blocking reads from the control loop | Zephyr SAADC driver init (as every `sp1` app); ladders at the board's gain 1/4, VDD/4 (adc-keys, system workqueue), faders and battery at upstream's settings, blocking reads from the control loop | the mixed per-channel settings: no |
| I2S | target mode, `NRF_I2S->ENABLE = 0` and pins disconnected before power-off | same, also on the exit path | upstream only |
| I2C0, codecs (P0.09, P0.13, P0.15) | raw register sequences, pins driven by the app | same (the SDK codec drivers are not built); the board's hogs hold them low until then | upstream only |
| charger (P0.21, P0.22, P0.24) | pin configuration written directly | same, over the board's bq24232 driver setup (same levels) | upstream only |
