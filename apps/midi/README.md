# apps/midi: sp1-midi on the sp-1ral SDK

USB MIDI 2.0 controller for the SP-1. Port of
[ericlewis/sp1-midi](https://github.com/ericlewis/sp1-midi) at commit
`43f5eae90d999a7defd9a20d06cd1bf4612fa235`. MIT license, "Copyright (c) 2026 Eric Lewis"
(full text in `sdk/THIRD_PARTY.md`). The upstream `app/` and `subsys/power/` files have
no SPDX lines; each copied file now has an attribution header (`SPDX-License-Identifier: MIT`),
and every change is marked `sp-1ral:`.

```sh
sprl build -p always -b sp1 -d build/midi sp-1ral/apps/midi                     # 0x30000, launcher
sprl build -p always -b sp1 -S sp1-standalone -d build/midi-sa sp-1ral/apps/midi # 0x20000, no launcher
```

## Status

**Hung on hardware 2026-12-16** (unit U1, first two runs). USB stayed enumerated and Play 1
lit, but Track keys, faders, the Track1+4 exit, the Function 3 s power-off and the CDC shell
all went dead: the system workqueue had stopped, and the timer-fed WDT kept the device alive.
Cause not proven. Ruled out by reading the drivers: a deadlock inside the SAADC driver from
two concurrent `adc_read()` callers (they serialize on the ADC context lock). Found and fixed:
upstream used the SAADC, the USB MIDI TX queue and the LED PWM from several threads at once
(below), and had no stack-overflow guard. **The fixed version has not run on hardware yet.**

If it hangs again: once the SDK feeds the WDT only while the system workqueue is alive
(in progress), the WDT reset brings the launcher menu back; with the SDK's timer feed it
still traps until the battery is pulled. Start the app again and type `diag` on the CDC shell: it
prints the thread and PC/LR that were running 2 s into the stall (`idle` = the workqueue
was blocked; any other name = that thread was spinning).

## Controls (same as upstream)

| Input | MIDI (channel 1, group 0) |
|---|---|
| Faders 1-4 | CC 1-4 |
| Track 1-4 | notes 60-63 (+12 x octave), track LED lit while held |
| Back / Fast-forward rocker | octave -1 / +1 (±5) |
| Volume down / up | CC 7, steps of 10 |
| Play | MMC Play / Stop toggle |
| Function press | MMC Record on / off toggle |
| Host note-on 60-63 | track LED brightness = velocity |

USB 1209:0001, "Teenage Engineering" / "SP-1 MIDI Controller", MIDI 2.0 + CDC-ACM shell.

## Files

| here | upstream | changes |
|---|---|---|
| `src/main.cpp` | `app/main.cpp` | `core::watchdog` calls dropped; logs handoff + `sprl_reset_reason()`; `<hal/nrf_power.h>` dropped (unused); `sprl_on_exit()`/`sprl_on_poweroff()` send All Notes Off; fader setup moved off main (`fader_work`); hang record + `diag` shell command |
| `src/AppStateMachine.[ch]pp` | `app/AppStateMachine.[ch]pp` | WDT feeds, Function-hold timer, ShuttingDown + DeepSleep states removed; Running submits `fader_work` instead of reading the faders itself |
| `src/PowerManager.[ch]pp` | `subsys/power/PowerManager.[ch]pp` | reset-cause read/clear, `prepare_for_system_off()`, `function_button_pressed()` removed; unused `battery_level_from_mv()` removed (-Wunused-function) |
| `src/MidiController.[ch]pp` | `app/MidiController.[ch]pp` | `midi1_voice()` builds the UMP word unsigned instead of `UMP_MIDI1_CHANNEL_VOICE()` (-Wnarrowing in C++); `send_ump()` (locked send); fader channel setup with checked returns |
| `src/Leds.[ch]pp` | `app/` | `leds::pwm_set()` (locked PWM write) |
| `include/stem_player/Smf.hpp` | same | none |
| `prj.conf` | `prj.conf` | `CONFIG_PM=y` dropped (not selectable on nRF52840 in 4.5); `CONFIG_RING_BUFFER` (deprecated, unused) and `CONFIG_DISK_ACCESS` (unused) dropped; `CONFIG_SPRL_EXIT_HOLD_MS=3000`; MPU stack guard; usbd stack 768 -> 1024 |
| `app.overlay` | `app.overlay` | only `usb_midi` + `adc_keys_transport` kept (see below) |

Not copied: `subsys/system/Watchdog.*`, `ResetBreadcrumbs.*` (they were the `nrf.h`
failures on 4.5), the board, the drivers (the SDK has its own copies).

## Why

- **`nrf.h` not found.** Only `Watchdog.cpp` and `ResetBreadcrumbs.cpp` include `<nrf.h>`.
  Both are dropped, so no include fix was needed. The rest uses the nrfx HAL headers
  (`<hal/nrf_power.h>`, `<hal/nrf_temp.h>`), which Zephyr 4.5 still exports. The MDK copy is at
  `modules/hal/nordic/nrfx/bsp/stable/mdk/nrf.h` (`zephyr/modules/hal_nordic/nrfx/CMakeLists.txt`
  `MDK_DIR`). For new code use `<hal/nrf_*.h>` or `<nrfx.h>`.
- **WDT.** Upstream `Watchdog.cpp` configured and started WDT channels itself, and on expiry
  wrote `NRF_POWER->GPREGRET` (forbidden: the TE bootloader reads it). The SDK kit feeds every
  enabled reload register (see `sdk/Kconfig` for when). Now there is one feeder.
- **ResetBreadcrumbs.** Dropped. It read RESETREAS/GPREGRET in a SYS_INIT, but the kit has
  already cleared RESETREAS by then. The kit keeps the value in `sprl_reset_reason()`.
- **Power-off.** Upstream polled Function, and after 3 s ran an LED fade then `sys_poweroff()`.
  The kit does the same thing at the same 3 s (`function_longpress` -> `INPUT_KEY_POWER` ->
  `sprl_poweroff()`), so the two would race. The app copy is removed. `sprl_poweroff()`
  also puts the codecs, BT, eMMC, button rail and oscillator down.
- **Overlay.** Board `sp1` already enables `adc_keys_track`, `buttons`, `function_longpress`,
  and a CDC-ACM node (`board_cdc_acm_uart`, the chosen console/shell). Upstream's `cdc_acm_uart0`
  would have added a second CDC interface. `CONFIG_CDC_ACM_SERIAL_INITIALIZE_AT_BOOT=n` is kept,
  so the app's own `usbd` context (1209:0001) registers MIDI + the board CDC node.

## Behavior vs upstream

- **Track1+Track4.** The chord sends note-on 60 and 63 (with the octave offset), as upstream.
  Held for **3 s** (`CONFIG_SPRL_EXIT_HOLD_MS=3000` in `prj.conf`; the SDK default is 1.2 s),
  the LEDs light, and on release of the Track keys the kit calls `sprl_exit()`: the device
  reboots into the launcher menu (or into itself, standalone). Shorter holds are a normal
  two-note chord, so short sustained chords are safe; a T1+T4 chord held 3 s or more exits.
- **All Notes Off on exit/power-off.** `sprl_on_exit()` and `sprl_on_poweroff()` (SDK hooks,
  `main.cpp`) send CC 123 (All Notes Off) on channel 1, the only channel this app plays, then
  wait 20 ms for USB to send it, well inside the hook bound (`CONFIG_SPRL_HOOK_MAX_MS`, 2 s).
  The hooks run on the SDK's end thread, not the system workqueue that does the USB send
  (before that fix the sleep blocked the send).
  Nothing is sent if the host never opened the MIDI interface.
- **Function long-press.** Press still toggles MMC record. At 3 s the device powers off right away,
  with no LED fade (upstream had a fade).
- **WDT.** The SDK kit feeds it; the app never does. Upstream fed a 5 s software channel
  from main's HSM. Here main only sleeps and submits `fader_work`; the work itself (keys,
  faders, USB TX, Function long-press) runs on the system workqueue.
- **One user per shared resource** (upstream shared each one between threads):
  - SAADC: the faders are set up and read on the system workqueue, the thread that runs
    the two adc-keys drivers, so only one conversion is ever in flight. Upstream called
    `adc_channel_setup()` from main without checking the result; it takes no ADC lock and
    returns -EBUSY if adc-keys is mid-conversion, which leaves that fader dead for good.
  - USB MIDI: `usbd_midi_send()` writes an unlocked ring buffer and is called from the
    system workqueue, the usbd thread and the kit's end thread. All sends go through
    `midi::send_ump()` (one mutex).
  - LEDs: `pwm_set_pulse_dt()` busy-waits for a PWM stop another caller asked for, so all
    app LED writes go through `leds::pwm_set()` (one mutex). The kit's own LED writes
    (exit acknowledgment, power-off) do not use it.
- **Stack guard.** `CONFIG_ARM_MPU` + `CONFIG_HW_STACK_PROTECTION` as in the launcher: an
  overflow faults and the kit reboots to the menu. Upstream had no guard and a 768 B usbd
  thread stack; it is 1024 B here.
- Same as upstream: `PowerManager::service_tick()` is never called, so battery / thermal polling
  doesn't run. The charger is enabled once at boot.
