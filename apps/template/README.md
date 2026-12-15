# template

Smallest sp-1ral app: blinks Play 1, logs hello + the handoff block over USB CDC-ACM.
The safety kit is on by default (WDT feeding, fatal error -> reboot, Function held 3 s ->
power off, Track1+Track4 held ~1.2 s -> back to the launcher).

Copy this folder to start a new app. No `BOARD_ROOT` lines are needed: board `sp1` and the
SDK come from the sp-1ral Zephyr module.

## Build

```sh
cd sp-1 && source .venv/bin/activate   # workspace root (parent of sp-1ral)

# For the launcher (default): linked at 0x30000, the launcher's app slot.
sprl build -p always -b sp1 -d build/template sp-1ral/apps/template

# Standalone: linked at 0x20000, started directly by the TE bootloader.
# This BYPASSES the launcher. Flashing it overwrites the launcher if one is installed.
sprl build -p always -b sp1 -S sp1-standalone -d build/template-sa sp-1ral/apps/template
```

Output: `build/<dir>/zephyr/zephyr.bin`. Check the link address with
`arm-zephyr-eabi-nm build/<dir>/zephyr/zephyr.elf | grep _vector_table`
(0x30000 launcher, 0x20000 standalone).

## Flashing

> **Warning:** flashing any custom firmware through the TE bootloader **wipes the stock
> Teenage Engineering firmware for good.** There is no official image to restore it.

- Launcher build: pack it with `tools/sprl_pack.py pack build/template/zephyr/zephyr.bin ...`.
  Nothing installs a `.sprl` into the library yet (ROADMAP M3/M5). Do not flash a 0x30000
  image through the TE bootloader: the bootloader jumps to 0x20000. `tools/te_flash.py`
  refuses it (it reads the link address from `build/template/zephyr/.config`).
- Standalone build: flash `zephyr.bin` with the TE bootloader (hold Track 1 + Track 4 while
  plugging in USB-C). The TE bootloader region (0x00000-0x20000) is never touched.

## Console

The board routes the console to USB CDC-ACM. Logging waits ~4 s at boot for the host
to open the port.
