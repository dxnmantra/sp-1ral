# spike: day-1 hardware probes on a real SP-1

Read-only probes T0-T8 for the open hardware questions: S1-S4, whether the bootloader leaves the
LF clock running, and VBUS wake (the Conclusions block of [LOG-TEMPLATE.md](LOG-TEMPLATE.md)).

## Build

```sh
cd sp-1 && source .venv/bin/activate   # workspace root (parent of sp-1ral)
sprl build -p always -b sp1 -S sp1-standalone -d build/spike sp-1ral/apps/spike
# -> build/spike/zephyr/zephyr.bin (~119 KB, linked at 0x20000; a build without the
#    snippet fails a BUILD_ASSERT)
```

Board `sp1` (the SDK board), not sp1-midi's `stem_player`: T7 reuses the SDK eMMC driver
unchanged, built without its write path (`CONFIG_SPRL_EMMC_WRITE=n`, so no eMMC write
code is linked). It also gets the same RAM layout as the launcher and apps (sram0 ends at
0x2003FF00) and has the CDC ACM shell built in.

## Before you flash: read this

- **Flashing replaces the stock TE firmware for good.** There is no public stock binary to
  restore it. Do everything you want to do with the stock firmware first (note the TE
  firmware version and the album that is on it).
- The spike never writes below 0x20000, never writes 0xFF000, GPREGRET, UICR or the eMMC.
- Recovery at any point: power off, hold Track1+Track4, plug in USB-C (Track 1 LED = bootloader),
  then reflash. **Never hold Track1+Track4 at power-on unless you want the bootloader.**

## Commands

| Command | Test | Writes? |
|---|---|---|
| `spike all` (= `report`) | T0, T1 status, T2/T3 map, T4 summary, T5, T6, T7, T8 in one block | no (T7 powers the eMMC and reads block 0) |
| `spike t0` | T0 registers at the reset vector + LF clock verdict + T8 RESETREAS decode | no |
| `spike selfwrite` | T1 (S1+S2): writes `MOD1` into 3 pages of the spike's **own** image (three dedicated 4 KB marker pages: 0x21000 after the vectors, one in .rodata, one placed last by `src/last_page.ld` after the .data load image; each page holds only its marker, and `selfwrite` refuses any other page) | **own flash only** |
| `spike ramfill` | T2: fills all RAM above the image (incl. 0x2003FF00-0x20040000), GPREGRET2=0xC0 | free RAM + GPREGRET2 |
| `spike reboot` / `wdtreset` / `off` | resets: soft (SREQ) / WDT (stops feeding, ~5 s) / SYSTEM_OFF; stamp GPREGRET2 0xC1/0xC2/0xC3 | GPREGRET2, resets |
| `spike pinlog` | Function (P0.27) and VBUS: every change since boot (kept across an unplug), plus every pin that can wake SYSTEM_OFF | no |
| `spike offx <drop\|keep> <fn\|usb>` | SYSTEM_OFF variants: button rail P1.10 off (the old sequence) or kept high (normal); wake on Function + USB (normal) or USB plug-in only | GPREGRET2, resets |
| `spike ramcheck` | T2+T3: RAM ranges that survived (`+` intact, `-` changed) + whether GPREGRET2 survived | no |
| `spike ff000 [full]` | T4: 0xFF000 crc32, first/last 64 B, non-FF count; `full` = hex of the non-FF lines. Also summarizes 0xFE000 (next to the bootloader's page, not ours: watch for foreign writes) and 0x2F000 (the launcher's lstate page; the standalone spike's own code covers it) | no |
| `spike uicr` | T5: NFCPINS, APPROTECT + FICR variant, ACL regions | no |
| `spike boottiming` | T6: ladder/Function samples from the first 500 ms of **this** boot | no |
| `spike emmc` | T7: init, SEC_COUNT, block 0 crc32 + first 32 B | no (read only) |
| `spike adc` | live ladders for 10 s (button mapping) | no |

GPREGRET2 codes 0xC0-0xC3 are the spike's own; they collide with nothing in CONTRACTS §2a or
its list of codes other firmwares use, and the spike clears only these at boot (after T0 read them).

## Day-1 procedure (in this order)

Connect with `picocom /dev/ttyACM0` (reconnect after every reset). Paste every output into the
log entry (format: [LOG-TEMPLATE.md](LOG-TEMPLATE.md)), in the section with the same name.

Or without a terminal: `sprl web`, open `http://127.0.0.1:8766/device/` (Chromium). The Flash tab
does step 1 and step 8's reflash; the **Console + spike tests** tab walks steps 2-8 (instructions,
one button per command, Reconnect after each reset, a confirm before `selfwrite`) and builds the
log entry with every output under its section (Copy log entry / Download).

1. **Flash** (stock firmware is lost from here): solderless.engineering → firmware utility →
   bootloader (hold Track1+Track4, plug USB-C, Track 1 LED) → drop `zephyr.bin`.
   Alive = **Play 1 LED (top of the play row) blinks, Track 1 LED lit**, `lsusb` shows `1209:0005 sp-1ral spike`.
2. **First boot:** `spike all`. Paste as `first boot`. This is the only boot straight after
   the bootloader's post-flash reset: T0 = what the bootloader leaves, T4 = 0xFF000
   right after a web flash, T7 = the stock eMMC (`ALBUM_PRESENT` expected).
   Also `spike ff000 full` (paste as `T4 after flash 1`).
3. **T8 / VBUS wake:** `spike off`, unplug USB, wait 5 s, plug USB → `spike t0` (expect `VBUS`).
   Then `spike off`, unplug USB, press Function, plug USB → `spike t0` (expect `OFF`).
4. **T6 / S4:** for each of: no extra key, Function+Play, Play alone, Function+Track1:
   `spike off`, unplug USB, hold the keys, press Function to power on, keep holding ~1 s,
   release, plug USB → `spike boottiming`. Paste each with its combo name. (The launcher waits
   150 ms; `settled=` says whether that's enough.)
5. **T2/T3, three reset types** (each: fill, reset, check):
   - `spike ramfill` → `spike reboot` → `spike ramcheck`
   - `spike ramfill` → `spike wdtreset` (≈5 s) → `spike ramcheck`
   - `spike ramfill` → `spike off` → press Function → `spike ramcheck`
   Optional: repeat the soft-reset one 10 times (the CONTRACTS RAM block passes at 10/10).
   SYSTEM_OFF normally loses RAM (RAM retention is off by default), so a `-` map there is expected.
6. **Optional, research Q7.4:** leave it idle 5 min on battery, then `kernel uptime` and `spike t0`.
   An uptime under 5 min means something reset it.
7. **T1 / S1+S2 (writes its own flash):** `spike selfwrite` (all three `PASS` = S2 PASS) →
   `spike reboot`.
   - Comes back with **Track 1+2 lit** and `T1 ... MOD1 ... S1 PASS` = the bootloader doesn't check the image.
   - Sits in the bootloader (`lsusb` = `2367:1701`, Track 1 LED) = **S1 FAIL**, it checks the
     image. Recover: reflash `zephyr.bin`, note it.
   If it passed, also do `spike off` → Function → `spike all`, so both boot paths are covered.
8. **T4 after a second flash:** reflash the same `zephyr.bin` through the web flasher, then
   `spike ff000 full` (paste as `T4 after flash 2`). Same crc32 as step 2 = the web flash doesn't
   rewrite 0xFF000. The T1 markers are back to `ORIG`.

Report back: post the log entry in a [GitHub issue](https://github.com/dxnmantra/sp-1ral/issues). LF clock = step 2's `LFCLK` line, VBUS wake = step 3,
S4 = step 4, S3 = step 5, S1/S2 = step 7.
