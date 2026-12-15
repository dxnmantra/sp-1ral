# sp-1ral SDK

A Zephyr module (`zephyr/module.yml` at the repo root) that every sp-1ral app builds
against. sprl finds it because sp-1ral is the manifest repo, so apps need no
`BOARD_ROOT`/`DTS_ROOT` lines. Compile-time only (D-002): the only run-time interface is
the handoff block and `sprl_exit()`.

## What's in it

| Path | What |
|---|---|
| `boards/teenageengineering/sp1/` | Board `sp1` (HWMv2), from sp1-midi `stem_player`. Changes: `&lfclk { k32src = "synth"; }` (D-004), CONTRACTS §1 partitions (app at 0x30000), `sram0` = 0x3FF00 (handoff block kept free), USB CDC-ACM console, `buttons` + `function_longpress` + `adc_keys_track` enabled for the safety kit. |
| `boards/.../sp1/dts/bindings/` | cs42l42, tas2505, bq24232, stem-emmc bindings. They live in the board dir so they load only for `-b sp1` (see below). |
| `dts/bindings/vendor-prefixes.txt` | `teenageengineering` |
| `snippets/sp1-standalone/` | Relinks any app at 0x20000 using 0x20000-0xFD000. **Bypasses the launcher.** |
| `drivers/` | CS42L42, TAS2505 codecs and BQ24232 charger from sp1-midi, ported to Zephyr 4.5. Built when `CONFIG_AUDIO_CODEC` / `CONFIG_CHARGER` are on. |
| `include/sprl/abi.h` | CONTRACTS §1 constants, §3 image header, §3a app tag, §5 lstate, with `BUILD_ASSERT`s. |
| `lib/sprl/tag.c`, `tag.ld` | CONTRACTS §3a app tag at image offset 0x100, linked into every `CONFIG_SPRL` build and sealed post-build by `tools/sprl_pack.py seal` (D-025). The launcher boots only tagged, sealed images. |
| `include/sprl/handoff.h`, `lib/sprl/handoff.c` | CONTRACTS §2 handoff block at 0x2003FF00 + `sprl_exit()`. |
| `include/sprl/sprl.h`, `lib/sprl/safety.c` | Safety kit. |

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
  - Every enabled WDT reload register fed in `PRE_KERNEL_1`. The kit never starts the WDT
    (the TE bootloader does, ~5 s).
  - `CONFIG_SPRL_WDT_TIMER_FEED` (default y): feed every 1 s from a `k_timer`. That runs
    in ISR context, so a hung thread is fed forever. Set it to n to feed from your own
    thread(s) with `sprl_wdt_feed()` at least every ~4 s: a hung thread then resets the
    device, and so does a missed feed in a long blocking call. The launcher uses n (D-014).
  - `k_sys_fatal_error_handler`: GPREGRET2 = FAULT (0x5D), cold reboot. The launcher then
    opens its menu instead of relaunching the app (D-011).
  - `CONFIG_SPRL_POWER_KEY` (default y): `INPUT_KEY_POWER` (Function held 3 s,
    `function_longpress`) -> `sprl_poweroff()`.
  - `CONFIG_SPRL_EXIT_GESTURE` (default y): Track1+Track4 (exactly those two) held
    `CONFIG_SPRL_EXIT_HOLD_MS` (default 1200) -> all LEDs on -> `sprl_exit()` once
    every Track key is released (the TE bootloader enters DFU if 1+4 are held at reset).
    Not released within 10 s: cancelled.
  - `CONFIG_SPRL_EMMC` (default n): bit-bang eMMC driver, `sprl/emmc.h`. Read only.
    - `CONFIG_SPRL_EMMC_WRITE` (default n): adds `sprl_emmc_write()` and
      `sprl_emmc_set_write_window()`; without it a write call is a link error. Every write
      outside the window (set once at init; none set = all refused) returns -EPERM. Only the
      installer sets it (window = the 32 library slots). Apps must not write the image
      library (CONTRACTS §4, D-020).
- `sprl_exit()` always writes 0x5A (OPEN_MENU) to GPREGRET2, the primary handoff
  channel (D-006); the RAM block is best effort. GPREGRET itself is never written.
- `sprl_wdt_feed()`: feed every enabled WDT reload register now.
- Weak hooks `sprl_on_exit()` / `sprl_on_poweroff()`: define them to run code just
  before the reboot / SYSTEM_OFF (e.g. MIDI note-offs). The timer keeps feeding the WDT for
  at most `CONFIG_SPRL_HOOK_MAX_MS` (default 2000); a hook that hangs ends in a WDT
  reset, so exit/poweroff can't be blocked for good. Keep them short. They run on the
  kit's own end thread (stack `CONFIG_SPRL_HOOK_STACK_SIZE`, default 1024), never on the
  system workqueue or in an ISR, so they may sleep and use drivers that finish on the
  system workqueue (USB MIDI TX); `sprl/sprl.h` has the full contract (D-029).
  `sprl_exit()`/`sprl_poweroff()` hand over to that thread and park the caller; don't
  call them from an ISR.

The kit uses the input subsystem, so your app gets the same key events
(`INPUT_CALLBACK_DEFINE`). Don't use Function long-press or Track1+4 for anything else.

**If you turn a gesture off, you must provide another way out.** Apps that play the Track
keys as an instrument may lengthen `CONFIG_SPRL_EXIT_HOLD_MS` or set
`CONFIG_SPRL_EXIT_GESTURE=n`, and apps may set `CONFIG_SPRL_POWER_KEY=n`. Such an app
must then call `sprl_exit()` / `sprl_poweroff()` from its own control and document
that control in its README. The launcher's power-on combo (Function + Play) and the TE
bootloader's Track1+4 recovery still work either way.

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
manifest now (D-027), so they could move to `sdk/dts/bindings/`; nothing requires it.
