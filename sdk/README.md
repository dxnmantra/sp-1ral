# sp-1ral SDK

A Zephyr module (`zephyr/module.yml` at the repo root) that every sp-1ral app builds
against. sprl finds it because sp-1ral is the manifest repo, so apps need no
`BOARD_ROOT`/`DTS_ROOT` lines. Compile-time only: the only run-time interface is
the handoff block and `sprl_exit()`.

## What's in it

| Path | What |
|---|---|
| `boards/teenageengineering/sp1/` | Board `sp1` (HWMv2), from sp1-midi `stem_player`. Changes: `&lfclk { k32src = "synth"; }`, CONTRACTS §1 partitions (app at 0x30000), `sram0` = 0x3FF00 (handoff block kept free), USB CDC-ACM console, `buttons` + `function_longpress` + `adc_keys_track` enabled for the safety kit. |
| `boards/.../sp1/dts/bindings/` | cs42l42, tas2505, bq24232, stem-emmc bindings. They live in the board dir so they load only for `-b sp1` (see below). |
| `dts/bindings/vendor-prefixes.txt` | `teenageengineering` |
| `snippets/sp1-standalone/` | Relinks any app at 0x20000 using 0x20000-0xFD000. **Bypasses the launcher.** |
| `drivers/` | CS42L42, TAS2505 codecs and BQ24232 charger from sp1-midi, ported to Zephyr 4.5. Built when `CONFIG_AUDIO_CODEC` / `CONFIG_CHARGER` are on. |
| `include/sprl/abi.h` | CONTRACTS §1 constants, §3 image header, §3a app tag, §5 lstate, with `BUILD_ASSERT`s. |
| `lib/sprl/tag.c`, `tag.ld` | CONTRACTS §3a app tag at image offset 0x100, linked into every `CONFIG_SPRL` build and sealed post-build by `tools/sprl_pack.py seal`. The launcher boots only tagged, sealed images. |
| `include/sprl/handoff.h`, `lib/sprl/handoff.c` | CONTRACTS §2 handoff block at 0x2003FF00 + `sprl_exit()`. |
| `include/sprl/sprl.h`, `lib/sprl/safety.c` | Safety kit. |
| `include/sprl/store.h`, `lib/sprl/store.c` | CONTRACTS §11 app store (`CONFIG_SPRL_STORE`); host test in `lib/sprl/tests/`. |
| `include/sprl/status.h`, `lib/sprl/status_pat.c`, `status.c` | CONTRACTS §13 status patterns: the generator (also used by the launcher) and the API (`CONFIG_SPRL_STATUS`); host test in `lib/sprl/tests/`. |

## Using it

```cmake
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
```
```sh
sprl build -b sp1 path/to/app                      # for the launcher (0x30000)
sprl build -b sp1 -S sp1-standalone path/to/app    # standalone (0x20000), no launcher
```
```c
#include <sprl/sprl.h>

struct sprl_handoff h;
if (sprl_handoff_read(&h)) { /* launched by the launcher: h.image_slot, h.boot_reason */ }
sprl_reset_reason();   /* RESETREAS from this boot (the kit clears the register) */
sprl_exit();           /* back to the launcher menu */
sprl_poweroff();       /* clean power-down -> SYSTEM_OFF */
```

See `apps/template/` for a full app.

## Kconfig

- `CONFIG_SPRL` (default y on `sp1`): handoff + `sprl_exit()`.
- `CONFIG_SPRL_SAFETY` (default y):
  - RESETREAS captured then cleared in `PRE_KERNEL_1`.
  - Watchdog. The kit never starts the WDT (the TE bootloader does, ~5 s). It feeds once in
    `PRE_KERNEL_1`, then only from a 500 ms timer ISR, and only while all of these hold
    (`sprl/sprl.h` has the details):
    - the kit's heartbeat (a system workqueue item that reports an input event every
      500 ms) reached the kit's input callback within 2 s. That proves the key drivers,
      the 3 s power-off and the Track1+4 exit can still run. A blocked system workqueue,
      a stuck input thread or a spinning cooperative thread resets the device in ~7 s;
    - every app channel is within its deadline. `CONFIG_SPRL_WDT_APP_FEED=y` makes
      `sprl_wdt_feed()` channel 0 (call it at least every ~4 s from boot; the launcher,
      installer and engine use it). `sprl_wdt_channel_add(name, deadline_ms)` +
      `sprl_wdt_channel_feed(id)` add up to 3 more. While a kit gesture runs (Track1+4 or
      vol+ & vol- held or armed, Function held), late channels are ignored for at most 10 s,
      so the gesture finishes before a reset can catch Track1+4 held;
    - Function has not been held `CONFIG_SPRL_DEADMAN_MS` (dead-man, below);
    - once exit/power-off has started, only its deadline counts
      (`CONFIG_SPRL_HOOK_MAX_MS` + 1 s, + 5 s for power-off's Function-release wait).

    There is no ungated feed any more. `CONFIG_SPRL_WDT_TIMER_FEED` is deprecated and only
    kept so old `prj.conf` files build: `=n` means `CONFIG_SPRL_WDT_APP_FEED=y`.
  - Dead-man: holding Function until the device restarts (up to `CONFIG_SPRL_DEADMAN_MS`
    + ~5 s, ~13 s by default) restarts an app, even a frozen one, into the launcher. The
    timer ISR reads Function (P0.27) from the registers, and only while the button rail P1.10
    is driven high (an undriven rail reads as pressed); held `CONFIG_SPRL_DEADMAN_MS` (default
    8000), it stops feeding for good, the WDT resets within ~5 s, and the launcher opens its
    safe menu on a WDT reset. On a healthy app the 3 s power-off comes first. Tell users: "no
    response to any key: hold Function until the device restarts (up to ~13 s)". Kconfig
    keeps it at 8000 unless `CONFIG_SPRL_RESTART_KEY=y`, and at most 60000 (an app that uses
    Function as a long shift, with the restart as its everyday way out). Such an app may
    call `sprl_deadman_defer()` for each key press it sees under Function: the count starts
    again, so playing with Function held does not reset, while one continuous hold still
    resets after `CONFIG_SPRL_DEADMAN_MAX_MS` (120 s) and a hold with nothing else pressed
    after `CONFIG_SPRL_DEADMAN_MS` (rules and failure cases: `docs/SAFETY.md`).
  - Implies `CONFIG_REGULATOR` + `CONFIG_REGULATOR_FIXED`, so every app drives the button
    rail P1.10 (ladders, faders, Function), and `CONFIG_ARM_MPU` +
    `CONFIG_HW_STACK_PROTECTION`, so a stack overflow faults (reboot) instead of silently
    corrupting another thread. Under `INPUT_MODE_THREAD` the input thread runs at -1
    (cooperative, `CONFIG_INPUT_THREAD_PRIORITY`), above every preemptible app thread.
  - `sprl_led_set(led, pulse_ns)`: `pwm_set_pulse_dt()` under the kit's LED lock (a
    mutex: threads only). The kit's exit ack and power-off use it; use it for your own LED writes so
    they don't race the kit's.
  - `k_sys_fatal_error_handler`: GPREGRET2 = FAULT (0x5D), cold reboot. The launcher then
    opens its menu instead of relaunching the app.
  - `CONFIG_SPRL_POWER_KEY` (default y): `INPUT_KEY_POWER` (Function held 3 s,
    `function_longpress`) -> `sprl_poweroff()`.
  - `CONFIG_SPRL_EXIT_GESTURE` (default y): Track1+Track4 (exactly those two) held
    `CONFIG_SPRL_EXIT_HOLD_MS` (default 1200) -> all LEDs on -> `sprl_exit()` once
    every Track key is released (the TE bootloader enters DFU if 1+4 are held at reset).
    Pressing any other key while the LEDs are lit, or not releasing within 10 s: canceled.
    `sprl_exit_enable(false)` gates it (e.g. while a transport plays), `true` opens it again
    (a hold already in progress counts from then); open at boot.
  - `CONFIG_SPRL_RESTART_KEY` (default n): vol+ & vol- held `CONFIG_SPRL_RESTART_HOLD_MS`
    (default 2000): the LEDs blink at 4 Hz from 0.5 s, all on at the hold time ->
    `sprl_restart()` once both keys are up (released earlier: nothing; other keys don't
    cancel it). `sprl_restart()` runs `sprl_on_exit()`, clears the handoff block, writes
    GPREGRET2 = 0 (no request) and reboots: the launcher starts the same app again. Never
    gated. The pair level on the volume ladder must be in the board's adc-keys thresholds:
    it is not measured yet, so `sp1.dts` has none and the restart cannot be pressed on a
    device until it is; the test-only snippet `sprl-volpair-test` adds a stand-in level
    (2600 mV) for the sim and the emulator. `CONFIG_SPRL_RESTART_PAIR_MS` (default 50) is
    the app's pair window: a single vol press waits it before acting, so the pair never
    acts as a single press.
  - `CONFIG_SPRL_CONSOLE_BOOT` (default n): the kit drains the console every 50 ms; the line
    `sprl:boot-slot <n> <crc32>` (docs/CONTRACTS.md §2d) -> `sprl_boot_slot(n)`: the exit
    hook, then the launcher installs and runs slot n. Any app state, never gated. The host
    side is `tools/sprl_install.py to-installer` (slot 0). The app must not read the console.
  - While the kit draws (exit ack, restart blink, power-off), `sprl_led_set()` returns
    -EBUSY and leaves the LED alone.
  - `CONFIG_SPRL_EMMC` (default n): bit-bang eMMC driver, `sprl/emmc.h`. Read only.
    - `CONFIG_SPRL_EMMC_SPIM` (default n): data blocks over SPIM3 (`sprl_emmc_set_bus()`:
      bit-bang, 16 or 32 MHz; 16 MHz after init), multi-block reads as CMD23 + CMD18 and
      writes as CMD25; the last try of every block stays bit-banged. `sprl_emmc_stats()`
      counts CRC errors, timeouts, aborted bursts and fallbacks.
    - `CONFIG_SPRL_EMMC_WRITE` (default n): adds `sprl_emmc_write()` and
      `sprl_emmc_set_write_windows()` (up to 3 windows; `sprl_emmc_set_write_window()` for
      one); without it a write call is a link error. Every write outside the windows (set
      once at init; none set = all refused) returns -EPERM. The installer sets the library
      + mod slots, the sp-1ll song region and sp-1ll's app-store window (CONTRACTS §6, §11,
      §12). Apps must not write the
      image library (CONTRACTS §4).
  - `sprl/song.h`: the sp-1ll song region, catalog and song header (CONTRACTS §12), header
    only.
    - `CONFIG_SPRL_STORE` (default n): app store, `sprl/store.h` (CONTRACTS §11). One
      record of up to 15,872 bytes per app, in a fixed 32 KiB window picked by the app's
      name: `sprl_store_init(name)`, `sprl_store_load(buf, max)`,
      `sprl_store_save(buf, len, deadline)`. Sets the write window to that window, so the
      app can write nothing else; blank, corrupt or another app's data reads as empty.
      Host test: `sdk/lib/sprl/tests/run.sh`.
  - `CONFIG_SPRL_STATUS` (default n): the shared status patterns, `sprl/status.h`
    (CONTRACTS §13): `sprl_status_loading()`, `sprl_status_progress(pct)`,
    `sprl_status_error(code)`, `sprl_status_off()`, and `sprl_status_ready()` (a 400 ms confirm,
    then the LEDs are yours). One lowest-priority thread draws them (768 B stack); don't write
    the LEDs yourself between a status call and ready / off. Same patterns as the launcher's
    install. Host test of the generator: `sdk/lib/sprl/tests/run.sh`.
- `sprl/sim.h`: `sprl_sim_audio(lr, frames)` appends 48 kHz stereo frames to
  `<sim dir>/audio.wav` when the sim runs with `--sprl-audio=wav` (native_sim only).
- `sprl_exit()` always writes 0x5A (OPEN_MENU) to GPREGRET2, the primary handoff
  channel; the RAM block is best effort. GPREGRET itself is never written.
- `sprl_wdt_feed()`: feeds channel 0 (with `CONFIG_SPRL_WDT_APP_FEED`), not the WDT itself.
- Weak hooks `sprl_on_exit()` / `sprl_on_poweroff()`: define them to run code just
  before the reboot / SYSTEM_OFF (e.g. MIDI note-offs). Once the end thread has started,
  the whole sequence is fed for `CONFIG_SPRL_HOOK_MAX_MS` (default 2000) + 1 s (+ 5 s on
  power-off); a hook or driver call that hangs ends in a WDT reset. Keep them short. They run on the
  kit's own end thread (stack `CONFIG_SPRL_HOOK_STACK_SIZE`, default 1024), never on the
  system workqueue or in an ISR, so they may sleep and use drivers that finish on the
  system workqueue (USB MIDI TX); `sprl/sprl.h` has the full contract.
  `sprl_exit()`/`sprl_poweroff()` hand over to that thread and park the caller; don't
  call them from an ISR.

The kit uses the input subsystem, so your app gets the same key events
(`INPUT_CALLBACK_DEFINE`). Don't use Function long-press or Track1+4 for anything else.

**If you turn a gesture off, you must provide another way out.** Apps that play the Track
keys as an instrument may lengthen `CONFIG_SPRL_EXIT_HOLD_MS` or set
`CONFIG_SPRL_EXIT_GESTURE=n`, and apps may set `CONFIG_SPRL_POWER_KEY=n`. Such an app
must then call `sprl_exit()` / `sprl_poweroff()` from its own control and document
that control in its README. The Function dead-man, the launcher's power-on combo
(Function + Play) and the TE bootloader's Track1+4 recovery (from off or a reset) still
work either way.

## Standalone vs launcher

| | `-b sp1` | `-b sp1 -S sp1-standalone` |
|---|---|---|
| link address | 0x30000 (app slot) | 0x20000 |
| started by | the launcher | the TE bootloader, directly |
| flash with | the launcher | the TE bootloader |
| `sprl_exit()` | opens the launcher menu | reboots into the same app |

Flashing anything through the TE bootloader **wipes the stock TE firmware for good**.

## Why the bindings sit in the board directory

Historical: `apps/spike` once built for sp1-midi's board `stem_player`, with sp1-midi as a
module, and Zephyr refuses two bindings with the same `compatible`. Zephyr adds `BOARD_DIR` to
`DTS_ROOT`, so bindings under the board load only for `-b sp1`. sp1-midi is out of the
manifest now, so they could move to `sdk/dts/bindings/`; nothing requires it.
