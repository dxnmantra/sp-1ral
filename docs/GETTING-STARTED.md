# Getting started: launcher + first app on a stock SP-1

> **Status: early hardware.** On one real SP-1 so far: the launcher + installer bundle was flashed
> from the studio's device page and with `te_flash.py` and booted, slots were pushed to the eMMC
> library (from the device page and with `sprl_install.py`) and installed from the menu. Not yet
> run on a device: the standalone browser installer page, `apps/template`, the Track 1 + Track 4
> exit gesture. If you try it, please report what happened in a
> [GitHub issue](https://github.com/dxnmantra/sp-1ral/issues).

> **WARNING: flashing replaces the stock Teenage Engineering firmware for good.** There is no TE
> firmware image to put back. The TE bootloader (0x00000-0x20000) is never written, so it can
> still be entered from power-off (section 7), but the stem-player firmware is gone.

## Why a bundle

The TE bootloader (and solderless.engineering's firmware utility) writes **one** contiguous
`.bin` starting at 0x20000. A new device needs two things: the launcher at 0x20000 and an app at
0x30000 (`docs/CONTRACTS.md` §1). `tools/sprl_bundle.py` joins them:

```
0x20000  launcher zephyr.bin      (at most 0xF000 bytes)
         0xFF padding up to 0x30000 (covers the launcher state page at 0x2F000)
0x30000  app zephyr.bin            (bundle must end at or before 0xFD000)
```

The padding leaves the launcher's state page (0x2F000) erased. With no state page the launcher
boots an app at 0x30000 with a valid app tag and a sane vector table (`CONTRACTS.md` §5).

## 1. Prerequisites and setup

Linux x86_64 with `git`, `cmake`, `ninja`, `uv`, `curl`, `wget`, `xz` (see README "Setup").
About 300 MB of downloads.

```sh
mkdir sp-1 && cd sp-1
git clone <this repo> sp-1ral
sp-1ral/scripts/setup.sh        # venv + sprl update + Zephyr SDK; checks prerequisites first
source .venv/bin/activate
```

Optional: `ln -s "$PWD/sp-1ral/scripts/sprl" ~/.local/bin/sprl` runs `sprl` from any directory
without activating the venv (outside the workspace, relative paths are taken from `sp-1/`).

## 2. Build the launcher and an app

From the workspace root (`sp-1/`):

```sh
sprl build -p always -b sp1 -d build/launcher sp-1ral/launcher          # linked at 0x20000
sprl build -p always -b sp1 -d build/installer sp-1ral/apps/installer   # linked at 0x30000
```

**Recommended first app: the installer** (`apps/installer`). It is the only thing that can write
`.sprl` images into the eMMC library, so starting with it gets you a full setup without
another flash. Any other app (e.g. `apps/template`) works the same way in the bundle.

Use `-b sp1` **without** `-S sp1-standalone` for the app: the bundle needs a 0x30000 app.

## 3. Bundle

```sh
sp-1ral/tools/sprl_bundle.py bundle --launcher build/launcher --app build/installer -o bundle.bin
```

This writes `bundle.bin` and `bundle.bin.json` (sizes, sha256s, link addresses). It refuses a
launcher not linked at 0x20000 or larger than 0xF000 bytes, an app not linked at 0x30000 or larger than
0xCD000, and images whose vector tables look wrong. The link addresses come from each build's
`zephyr/.config`, so pass build dirs (or the `zephyr.bin` inside them), not copied files.

Optional host check, no device needed:

```sh
sp-1ral/tools/te_flash.py bundle.bin --dry-run --link-addr 0x20000 > /dev/null
# stderr ends with "bundle: ... sidecar verified" and "dry run OK"
```

## 4. Flash

Enter the TE bootloader: device **unplugged and off**, hold **Track 1 + Track 4**, plug in
**USB-C**, and keep holding until the **Track 1 LED** lights (section 7 has the details).

**Option A (preferred, used on hardware): the device page.** No terminal after setup, once
the udev rule in `tools/udev/` is installed (Linux). Run `sprl web` (it prints
`http://127.0.0.1:8766/device/` and opens nothing), open that URL in a Chromium-family browser,
**Flash** tab: pick `bundle.bin` (and, optionally, `bundle.bin.json` so the bundle is checked
against it), tick "linked at 0x20000", click **Flash…**, confirm the erase, pick the
"2367:1701" bootloader port. It is a port of `te_flash.py` (same packets, same checks) except
one: a browser can't read `zephyr/.config`, so you confirm the link address (the page says
when the vector table proves it). The **Console + spike tests** tab runs the spike's day-1
procedure (`apps/spike/README.md`).
Without a Chromium browser: `sprl studio --page=flash` opens the same Flash tab in a desktop
window (`tools/desktop/`, one-time `npm install` there; on Linux it offers to install the udev
rule). Its command palette (Ctrl+Shift+P or F1) reaches the same commands as the CLI.

**Option B: solderless.engineering firmware utility.** Connect, open the firmware
utility, drop in `bundle.bin`, flash. This is the path other SP-1 firmwares use.

**Option C (run on one SP-1): `te_flash.py`.** Needs `pyserial` (`uv pip install pyserial`).

```sh
sprl te-flash bundle.bin --link-addr 0x20000                  # all checks, dry run, no device
sprl te-flash bundle.bin --link-addr 0x20000 --confirm ERASE  # flash for real
```

`sprl te-flash` wraps `sp-1ral/tools/te_flash.py` (same checks) and flashes only when you type
the word ERASE (`--confirm` alone asks for it). `--link-addr 0x20000` is required because `bundle.bin` has no `zephyr/.config` beside it. If
`bundle.bin.json` is next to it, `te_flash.py` also checks the bundle against it and refuses a
bundle that was changed after it was built.

## 5. What you should see

After the flash the device reboots: TE bootloader → launcher at 0x20000 → no launcher state →
the app at 0x30000 has a valid app tag (its crc32 checks out, CONTRACTS §3a) and sane vectors →
the launcher starts it. With `apps/installer` that means
**Play 1 on** and a USB device `1209:5370 sp-1ral installer` (Play 1 blinking fast = it found
no usable eMMC). With `apps/template` (never run on hardware): Play 1 blinks and a CDC-ACM
console prints hello.

LED names: Track 1-4 run left to right; **Play 1 is the top Play LED** (P1.13) and Play 4 the
bottom one (P0.01), the same numbering as the Adafruit guide and the community wiki.

If the device opens the **menu** instead (the launcher judged the app bad, e.g. after a fault or
watchdog reset), use "boot app slot as-is": inside the menu, **hold Play, then
hold Function for 3 s**. The launcher records the current app slot as adopted and
boots it. It refuses if the app at 0x30000 has no valid app tag or bad vectors (then it stays in
the menu). This adopt gesture has not been tried on hardware yet.

The launcher also opens its menu in safe mode after power loss: after the battery runs
completely flat or is unplugged, the launcher opens its menu instead of the last app, since it
can't tell whether the app was cut off mid-run. Pick the app in the menu to start it. A normal
power-on with Function (from power-off) and a USB plug-in still behave as before.

## 5b. Fill the library with the installer

In the studio (`sprl studio`), device page, **launcher slots**: with the installer running, click
**connect installer…**, pick a slot, then **install .sprl…** (and **start** to run it). The same
from a terminal (`pyserial` needed: `uv pip install pyserial`):

```sh
sp-1ral/tools/sprl_pack.py pack build/installer/zephyr/zephyr.bin -o installer.sprl \
    --name installer --version 0.10.0 --icon 0b00000001
sp-1ral/tools/sprl_install.py push installer.sprl --slot 0   # slot 0 = installer (convention)
sp-1ral/tools/sprl_pack.py pack build/midi/zephyr/zephyr.bin -o midi.sprl \
    --name midi --version 0.3.0 --icon 0b00010001
sp-1ral/tools/sprl_install.py push midi.sprl --slot 1
sp-1ral/tools/sprl_install.py ls
sp-1ral/tools/sprl_install.py boot --slot 1    # launcher installs slot 1 and runs it
```

Put the installer in **slot 0** first: launcher menu (section 6) → slot 0 gets you back to the
installer. Every command works without hardware too:
`sprl_install.py --dry-run --sim-state card.img ...` runs the installer's real C core on a
fake eMMC. The eMMC push path has run on one SP-1, from the studio and with `sprl_install.py`
(`push`, `boot --slot`, `to-installer`, `song push`). Please report how it goes for you in a
[GitHub issue](https://github.com/dxnmantra/sp-1ral/issues).

### Browser installer

No Python: open `sp-1ral/tools/web/index.html` in a Chromium-family browser (Chrome, Edge,
Brave; Web Serial), click **Connect**, pick "sp-1ral installer" (1209:5370). It does the same
as `sprl_install.py`: info, list, push a `.sprl` (validated locally first), erase, boot a slot,
exit to the menu. Erase and boot ask first. On Linux, if the port won't open, see the
ModemManager note in `tools/web/README.md` (udev rule in `tools/udev/`). This page itself has not
been used on a device yet: the hardware pushes so far went through the studio's device page, which
uses the same client (`tools/web/sprl.js`), and through `sprl_install.py`.

## 6. Open the launcher menu

Hold **Function + Play** while powering on. The menu shows library slots on the LEDs.
The library is on the eMMC and is **empty** on a fresh device until you push images with the
installer (5b). The 64 slots are shown 8 at a time, in 8 pages:

- **Rocker FF / RW:** next / previous page. It wraps around (page 8 → 1, 1 → 8). The selected
  LED position is kept, so FF then RW returns to the same slot.
- **Page indicator:** each page has its own LED: Track 1-4 (left to right) = pages 1-4,
  Play 1-4 (top to bottom) = pages 5-8.
  When the menu opens and after each rocker press, only that LED lights, at full brightness,
  for 0.4 s. Then the slot view comes back: valid slots steady and dim, the selected slot
  blinking fast at full brightness. In the slot view the page LED keeps breathing: a slow fade
  up to full brightness and back, about 2.4 s per breath. When the page LED is also the
  selected slot, it blinks and the blink itself fades up and down, so both still show.
- **Track n** picks a column, **Play** switches rows (Track LEDs = first 4 slots of the page,
  Play LEDs top to bottom = last 4), a short **Function** press installs and boots the selected slot.
  An empty page can still be browsed; Function does nothing on an empty slot.
- The menu opens on the page of the last installed slot.

From a running app, holding Track 1 + Track 4 returns to the launcher (SDK safety kit; the hold
is ~1.2 s by default and an app may set a longer one): all LEDs light, and it leaves when you let
go. Changed your mind? Press any other key while the LEDs are lit and the app carries on. Not yet
seen working on hardware.

Holding **Function for 3 s** powers the device off (SDK safety kit). The Adafruit guide says 5 s:
that is CircuitPython's own timing, not this firmware's. Plugging USB in powers the device on, so
unplug first if you want it to stay off.

## 7. Recovery: back to the TE bootloader

The TE bootloader below 0x20000 is never written, but it only starts from **power-off**.
Plugging USB in does not reset a running device.

1. Unplug USB-C and power the device off (hold Function 3 s).
2. Hold **Track 1 + Track 4**, plug in USB-C, and keep holding until the **Track 1 LED** lights:
   steady = in the bootloader, blinking = writing. You have about 60 s to start a flash.
3. Changed your mind? Press **Function** in the bootloader to leave it and start the firmware.

From there you can flash a new bundle, the launcher alone, or any other 0x20000 firmware
(sp1-midi, a standalone app, ...). The stock TE firmware cannot be restored.

**If the app is frozen** and Function does not power it off: apps built with an SDK that has the
Function dead-man (added 2026-12-16; it worked on a real SP-1 running the installer) restart when you **hold
Function until the device restarts (up to ~13 s)**: held 8 s, the app stops feeding the
watchdog, the watchdog resets the device within ~5 s, and the launcher opens its menu in safe
mode. Apps built before that, or a standalone image, may stay frozen. Last resort: open the back
(2 Torx screws and a little glue) and unplug the battery, pulling the connector by its body, not
the wires; then start again from step 1.

**After reflashing the launcher bundle**, the installer starts. Before you launch anything from
the menu, connect the installer (section 5b) and erase every slot whose app is untested (the
studio's device page marks each slot "run on hardware" or "untested"), so the menu can't start
an app that freezes again. The device page's Flash tab walks through these steps.

## Troubleshooting

| Symptom | Likely cause / what to try |
|---|---|
| `sprl_bundle.py`: "can't tell where ... is linked" | You passed a copied `zephyr.bin`. Pass the build dir. |
| "app is linked at 0x20000" | App built with `-S sp1-standalone`. Rebuild without it. |
| "launcher is linked at 0x30000" | `--launcher` and `--app` swapped. |
| "image is 0x... bytes; max is 0xf000" (launcher) | Launcher outgrew its 60 KB space (the last page of its 64 KB region is its state page); that's a launcher bug, not a bundle one. |
| `te_flash.py`: "does not match its sidecar" | `bundle.bin` changed after bundling, or a stale `.json`. Re-run `sprl_bundle.py`. |
| `te_flash.py`: "no SP-1 bootloader (2367:1701)" | Not in bootloader mode: unplug, power off, hold Track 1 + Track 4, plug in USB-C, release when Track 1 lights (section 7). Or pass `--port`. |
| Flash completes, nothing lights up | The image may be corrupt (the bootloader does not confirm each chunk) or faulting. Re-enter the bootloader (section 7) and flash again; if that does not help, try flashing only the launcher, or a known firmware, and report it in a [GitHub issue](https://github.com/dxnmantra/sp-1ral/issues). |
| Device opens the menu instead of the app | After the battery ran completely flat or was unplugged: expected (safe menu), pick the app. Otherwise the launcher judged the app bad: a fault or watchdog reset (safe menu), or no valid app tag / bad vectors (an app not built with the SDK, or corrupted flash). In the menu: hold Play, then hold Function 3 s ("boot app slot as-is"). |
| `sprl_install.py`: "no installer found (1209:5370)" | The installer isn't running: launcher menu → slot 0, or flash the launcher + installer bundle. Or pass `--port`. |
| `sprl_install.py`: "no usable eMMC" | eMMC init failed (Play 1 blinks fast). Untested driver path; please report it in a [GitHub issue](https://github.com/dxnmantra/sp-1ral/issues). |
| Device reboots every ~5 s | Standalone (0x20000) firmware not feeding the TE bootloader's watchdog. Re-enter the bootloader (section 7) and flash something else. Under the launcher a watchdog reset opens the menu in safe mode instead. |
| No key responds, app frozen (Function 3 s does nothing) | The app hung in a way its watchdog checks don't catch. Hold Function until it restarts (up to ~13 s: 8 s dead-man + up to ~5 s watchdog; SDK apps from 2026-12-16 on) into the launcher's safe menu. If that fails, open the back and unplug the battery (section 7). |
