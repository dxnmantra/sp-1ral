# apps/sp66: SP-66 on the sp-1ral SDK

Three synthesized drum machines for the SP-1 (Roland TR-66, Korg Mini Pops 7, Elka Drumstar 64).
Port of [dustMason/sp-66](https://github.com/dustMason/sp-66) at commit
`54555f7b69ecd494d042d069b2074f425c21cad6`. MIT license, "Copyright (c) 2026 Jordan Sitkin"
(`LICENSE`, also in `sdk/THIRD_PARTY.md`). Upstream builds on its own material from Wakes,
sp1-tape-looper, SP-1-dev, sp1-midi and feldd; their notices are in `NOTICE` and `licenses/`,
copied unchanged. Every change to a copied file is marked `sp-1ral:`.

```sh
sprl build -p always -b sp1 -d build/sp66 sp-1ral/apps/sp66                     # 0x30000, launcher
tools/sprl_pack.py pack build/sp66/zephyr/zephyr.bin -o sp66.sprl --name sp66 --version 0.1.0 --icon 0b01100110
```

The build compiles the Drumstar sound bank generator (`tools/`) with the host C compiler and runs
it, as upstream does, so a host `cc` must be installed.

## Status

Version 0.1.0 (upstream has no version or tags). **Not yet run on hardware.** Builds on Zephyr
4.5 with no compiler warnings, links at 0x30000 (333260 B of the 0xCD000 slot). Passes the
emulator app gate (`emu/gate-apps.py`: `a-sp66`, `c-sp66`, `cfn-sp66`, `d-sp66`, `e-sp66`,
`p-sp66`). The emulator has no codecs and no audio output: it checks the audio loop, fader
scans, keys, the exits and the WDT paths, not the sound.

Controls: as upstream's README at the commit above, except as listed under "Behavior vs
upstream". USB: 2fe3:0004 (upstream's choice), "SP-66", MIDI 1.0 + CDC-ACM console.

## Files

| here | upstream | changes |
|---|---|---|
| `src/main.c` | `firmware/src/main.c` | see below |
| `src/codecs.[ch]` | `firmware/src/codecs.[ch]` | `sp1_feed_watchdog()` and its calls removed |
| `src/usb_midi.c` | `firmware/src/usb_midi.c` | `midi_get_desc()` takes the Zephyr 4.5 `const` signature |
| `src/usb_midi.h` | `firmware/src/usb_midi.h` | none |
| `core/*` | `src/*` (the synth, sequencer and controls) | none |
| `tools/ds64_bank*.c` | `tools/ds64_bank*.c` (host-side bank generator) | none |
| `CMakeLists.txt` | `firmware/CMakeLists.txt` | paths (`../src` -> `core`, `../tools` -> `tools`) |
| `prj.conf` | `firmware/prj.conf` | `KERNEL_BIN_NAME`, `ADC_ASYNC`, `WATCHDOG` dropped; `I2C_NRFX_TRANSFER_TIMEOUT` -> `I2C_TRANSFER_TIMEOUT_MS`; `CDC_ACM_SERIAL_INITIALIZE_AT_BOOT=n`; `SPRL_WDT_APP_FEED=y` |
| `app.overlay` | `firmware/app.overlay` + its board's `&adc` | fader channels only; `adc_keys_transport` enabled |
| `LICENSE`, `NOTICE`, `licenses/` | same | none |

Not copied: upstream's board (`stem_player`, the SDK's `sp1` replaces it), `docs/`, `tests/`,
`outputs/`, the analysis scripts in `tools/`, `Makefile`, `README.md`.

## Behavior vs upstream

- **WDT.** Upstream reloaded all eight WDT reload registers from the audio loop and before every
  codec I2C transfer, and tried `wdt_install_timeout()`. Now the SDK kit feeds the WDT only
  while its key path is alive, and the audio loop calls `sprl_wdt_feed()` (kit channel 0, 4 s,
  `CONFIG_SPRL_WDT_APP_FEED`) where upstream fed. A stalled system workqueue or a stalled audio
  loop resets the device into the launcher menu.
- **Faults.** Upstream's `k_sys_fatal_error_handler` (cold reboot, fault PC kept in `__noinit`
  RAM) is gone; the kit's reboots and tells the launcher. The console no longer prints
  `fault=`/`pc=`.
- **RESETREAS.** The kit reads and clears it before `main`; the console's `reset=` is
  `sprl_reset_reason()`.
- **Keys.** Upstream read both key ladders (AIN0/AIN1) itself at gain 1/6, internal reference,
  matched one level per key. The board's adc-keys drivers own those inputs (the kit's
  Track1+Track4 exit reads AIN0), so Track 1-4, Play, the rocker and the volume keys arrive as
  input events. One key held = that key, more than one = ignored (upstream: a chord matched no
  level). All four Track keys at once count as Play: on the ladder Play sits 3-8 mV above that
  chord (`sp1.dts`), and upstream's Play window covered both.
- **Faders.** Same channel settings as upstream (gain 1/6, internal reference, 20 us, set in
  `app.overlay`) and the same range (`FADER_MAX_RAW` 3701). They are now read with a blocking
  `adc_read()` on the system workqueue, the thread that runs adc-keys, so only one conversion
  is in flight. Upstream used `adc_read_async()` with a 10 ms timeout, then
  `nrfx_saadc_abort()` and direct `NRF_SAADC` reads; a lost conversion now stalls the workqueue
  and the kit resets the device (gate case `c-sp66`). Channel setup moved from `main` to the
  first scan and is retried, since `adc_channel_setup()` fails while adc-keys converts.
- **Function.** Read raw (`gpio_pin_get_raw()`): the board's gpio-keys configured the pin
  active low and owns it; upstream reconfigured it. Held 1.8 s, SP-66 stops the audio and
  calls `sprl_poweroff()` (upstream: its own power-off). The kit's 3 s power-off and its 8 s
  dead-man restart are unchanged. Upstream's separate 4 s reboot thread is gone.
- **Power-off.** `sprl_poweroff()` replaces `idle_until_wake()`. Upstream waited until USB was
  unplugged before SYSTEM_OFF; `sprl_poweroff()` powers down with USB plugged in and wakes on
  Function or USB. In the startup-error state (stage 8, blinking LEDs) the way out is now the
  kit's 3 s Function power-off or Track1+Track4 (upstream: Function 1.8 s).
- **Track1+Track4.** The kit's exit gesture (default 1.2 s hold). SP-66 ignores two keys held,
  so the chord does nothing else. `sprl_on_exit()` / `sprl_on_poweroff()` stop the audio loop
  and wait (up to 1 s) for `main` to stop I2S, park the codecs and re-enable charging, the
  teardown upstream ran before its power-off.
- **LEDs.** Written with `sprl_led_set()` (the kit's LED lock, the board's 1.024 ms period)
  instead of `pwm_set_cycles()` with a 1.000 ms period: the kit writes the same PWM channels for
  its exit acknowledgment and power-off, and one nRF PWM instance has one period. Same duty
  levels (0, 1/100, 1/18, 1/4) and LED order.
- **Pins the board owns.** No `device_init()` of PWM2/PWM3 (upstream's board deferred them;
  `sp1` starts them at boot), no P1.10 (button rail) setup (the board's `btn_com_reg` drives it).
- Same as upstream: charging is off (P0.21 high) while SP-66 plays, on again at teardown; the
  codec setup, I2S target mode, synth, sequencer, USB MIDI and console.

## Peripherals the TE bootloader already started

`docs/SAFETY.md`: don't re-initialize LFCLK/HFCLK, PWM2/3 or the SAADC unless verified on
hardware. SP-66 against that rule:

| peripheral | upstream | here | verified on hardware |
|---|---|---|---|
| LFCLK/HFCLK | not touched directly (USB and I2C drivers request HFCLK through Zephyr) | same; LF source from the board (`synth`) like every `sp1` app | upstream ran on hardware with its own board |
| PWM2/PWM3 | Zephyr PWM driver init (deferred), 1.000 ms period | Zephyr PWM driver init at boot (board `sp1`), 1.024 ms period | the period change: no |
| SAADC | Zephyr SAADC driver init; all channels gain 1/6, internal reference; async reads, `nrfx_saadc_abort()` | Zephyr SAADC driver init (as every `sp1` app); ladders at the board's gain 1/4, VDD/4 (adc-keys), faders at upstream's settings, blocking reads | the mixed per-channel settings: no |
| I2S | target mode, `NRF_I2S->ENABLE = 0` at teardown | same | upstream only |
| I2C0, codecs (P0.09, P0.13, P0.15) | raw register sequences, pins driven by the app | same (the SDK codec drivers are not built); the board's hogs hold them low until then | upstream only |
