# sp-1ral host tools

Python 3.10+, stdlib only. `te_flash.py` and `sprl_install.py` also need `pyserial` for a
real port (`uv pip install pyserial`); `--dry-run` does not (`sprl_install.py --dry-run` needs
`cc`).

> **WARNING: flashing replaces the stock TE firmware for good.** There is no TE firmware
> image to put back. The TE bootloader below 0x20000 survives (Track 1 + Track 4 + USB-C from
> power-off still enters it; `docs/GETTING-STARTED.md` §7), but the stem-player firmware is gone.

## `sprl_pack.py`: build and check `.sprl` images

`.sprl` = 256-byte header + raw `zephyr.bin` (see `docs/CONTRACTS.md` §3).

```sh
tools/sprl_pack.py pack build/app/zephyr/zephyr.bin -o app.sprl \
    --name "my app" --version 1.0.0 --icon 0b00010001
tools/sprl_pack.py inspect app.sprl
tools/sprl_pack.py seal build/app/zephyr/zephyr.bin   # sprl build already ran this
```

**App tag (CONTRACTS §3a).** Every SDK build links a 16-byte tag at image offset 0x100;
the SDK's post-build step runs `seal`, which writes the image size + crc32 into `zephyr.bin`
and the `zephyr.hex`/`zephyr.elf` beside it. `pack` and `sprl_bundle.py` seal again (no-op on a
sealed image) and refuse an image without a tag (not built with the sp-1ral SDK); `inspect`
refuses a stale seal. The launcher boots nothing without a valid tag.

**Link address.** Both tools read it from the build's `zephyr/.config`
(`CONFIG_FLASH_BASE_ADDRESS + CONFIG_FLASH_LOAD_OFFSET`, the file beside `zephyr.bin`). The
vector table can't prove it: a 0x30000 image over 64 KB has its reset handler inside
[0x20000, 0x20000+size) too. A `zephyr.bin` copied out of its build dir is refused unless you
pass `--link-addr` (which must agree with `.config` when both exist).

`pack` accepts only images linked at 0x30000 (`-b sp1`, no `-S sp1-standalone`): the
launcher rejects any other `load_addr`, so there are no standalone `.sprl` files. It also
checks size 0x111..0xCD000 bytes (launcher: `image_size > 8`, and the tag must end inside it), initial SP in
`(0x20000000, 0x2003FF00]`, reset vector Thumb and inside the image. The SP check only rejects
non-images; it can't tell whether `sram0` was shrunk to 0x3FF00.

**Safety kit gate.** `pack` refuses an app whose `zephyr/.config` lacks `CONFIG_SPRL_SAFETY=y`
(the SDK safety kit: watchdog feed, fault reboot, Function power-off, exit gesture), and a
`zephyr.bin` with no `.config` beside it, since the kit can't be confirmed. An app without the
kit can hang the device with no way out but the battery. `--unsafe` packs it anyway.

`inspect` validates the way the launcher does: magic, crc32, abi, header size,
`load_addr == 0x30000`, `flags == 0` and all reserved bytes zero (strict, same rule as the
launcher; new fields need an abi bump), size, sha256, vectors.

## `sprl_bundle.py`: launcher + first app in one image

The TE bootloader writes one contiguous image from 0x20000, so a new device gets both parts at
once (walkthrough: `docs/GETTING-STARTED.md`).

```sh
tools/sprl_bundle.py bundle --launcher build/launcher --app build/installer -o bundle.bin
tools/te_flash.py bundle.bin --link-addr 0x20000 --dry-run
```

- Layout: launcher (linked 0x20000, ≤ 0xF000 bytes), 0xFF padding to offset 0x10000, app
  (linked 0x30000, ≤ 0xCD000). Ends at or before 0xFD000. Both vector tables are checked.
- Link addresses come from each build's `zephyr/.config` (`link_addr()`); no override flag.
- Writes `bundle.bin.json`: components, offsets, sizes, sha256s, link addresses.
- The 0xFF padding covers the launcher state page (0x2F000), so a flashed bundle leaves it
  erased: with no lstate the launcher boots an app with a valid tag and sane vectors (CONTRACTS §5).
- `te_flash.py`: if `<bin>.json` sits beside the image, the image must also match it (sha256s,
  layout, 0xFF padding, app vectors at 0x30000). All the normal checks still run first.

## `te_flash.py`: flash through the TE factory bootloader

**Status: UNTESTED ON HARDWARE.** It is a line-by-line port of solderless.engineering's
firmware utility (`firmware.js` / `protocol.js`, mirrored in the `sp-1` reference library assets). The
tests compare its packets byte-for-byte with that JS running under node, but it has never
talked to a real SP-1. Use it only as a fallback when solderless.engineering is down.

```sh
tools/te_flash.py build/launcher/zephyr/zephyr.bin --dry-run   # fake device, packets as hex
tools/te_flash.py build/launcher/zephyr/zephyr.bin --yes       # real flash
sprl te-flash build/launcher/zephyr/zephyr.bin                  # same checks, dry run (no packet dump)
sprl te-flash build/launcher/zephyr/zephyr.bin --confirm ERASE   # real flash; --confirm alone asks for the word
```

- Input: a raw `zephyr.bin` **linked at 0x20000** (the launcher, or an app built with
  `-S sp1-standalone`), checked via `zephyr/.config` (see above). The TE bootloader always
  writes from 0x20000. 0x30000 app builds and `.sprl` files are refused.
- Enter the bootloader: unplug, power off, hold Track 1 + Track 4, plug in USB-C, keep holding
  until the Track 1 LED lights. The port is found by
  USB VID:PID `2367:1701`, or pass `--port /dev/ttyACM0`.
- Hard guards: no write below 0x20000; the image must end at or before 0xFD000 (app settings
  page); the vector table must pass the same checks as `sprl_pack.py`; `--yes` is required.
- Sequence: `0x52` state query → (`0x51` + re-enumerate if in upload mode) → `0x46` erase →
  `0x45` 240-byte chunks per 4 KB page (5 ms apart, 100 ms at each new page) → `0x48`
  last page → `0x48` counter → `0x50` reboot.
- The bootloader never acknowledges a `0x45` chunk, and the `0x48` reply carries no usable
  chunk count (it reads 0 on hardware), so a dropped chunk can't be detected on the wire. If
  the device doesn't come up after a flash, assume a corrupt image and flash again.
- After `0x51` the tool waits for the port to come back and requires a `0x53` state reply
  before it erases.
- One deliberate divergence from the JS: upload mode is detected only when the `0x53` payload
  is exactly the raw bytes `[1,0,5,1,0]`. The JS compares `payload.join("") == "10510"`,
  which also matches `[1,0,5,10]`, `[10,5,1,0]` or `[1,0,51,0]`. Those are string-joining
  artifacts, not documented states, so we don't treat them as upload mode.

## `sprl_install.py`: fill the eMMC image library

Talks to the installer app (`apps/installer`, USB CDC ACM `1209:5370`) with the CONTRACTS §6
protocol. **Status: run on one SP-1** (`push`, `boot --slot`, `to-installer`, `song push` with
and without `--set`). The installer's eMMC push/COMMIT path has also run on a device through the
studio (same protocol, `tools/web/sprl.js`).

```sh
tools/sprl_install.py info                       # installer version, eMMC size, lib_start
tools/sprl_install.py ls                         # 64 slots: name, version, size, sha256
tools/sprl_install.py status                     # last reset cause, booted slot, flash wear (0.3.0+)
tools/sprl_install.py stats [--clear]            # transfer timing: USB, eMMC, card, host (0.7.0+)
tools/sprl_install.py push app.sprl --slot 3     # chunked WRITE (4 KB), then COMMIT
tools/sprl_install.py rm --slot 3                # invalidate the header
tools/sprl_install.py boot --slot 3              # GPREGRET2 = 0x83, launcher installs slot 3
tools/sprl_install.py to-installer               # running app's console (2fe3:*) -> installer (CONTRACTS §2d)
tools/sprl_install.py --from-app push app.sprl --slot 3   # to-installer first if no installer is up
tools/sprl_install.py mod ls                     # 15 mod slots (installer 0.4.0+)
tools/sprl_install.py mod push blink.sprlmod --slot 0   # MOD_WRITE chunks, then MOD_COMMIT
tools/sprl_install.py mod rm --slot 0
tools/sprl_install.py song info                  # song region + catalog copy (installer 0.5.0+)
tools/sprl_install.py song ls                    # the sp-1ll catalog
tools/sprl_install.py song push a.sp1l           # SONG_WRITE (16 KB), SONG_CRC, then the catalog
tools/sprl_install.py song push --set a.sp1lset # a set record (sprl_song.py set): replaces the catalog's set
tools/sprl_install.py song rm --index 0
tools/sprl_song.py pack drums.wav bass.wav other.wav vocals.wav -o a.sp1l --bpm 120 --key Am
tools/sprl_song.py sim-put a.sp1l --sim-dir DIR  # into DIR/emmc.img + its catalog (sim)
tools/sprl_tune.py defaults -o tune.json         # sp-1ll's tuning record: defaults as JSON
tools/sprl_tune.py check tune.json               # validate like sp-1ll does at boot
tools/sprl_tune.py get / set tune.json / reset   # STORE_READ / STORE_WRITE (installer 0.6.0+)
tools/sprl_tune.py sim-put tune.json --sim-dir DIR
```

- The first `song push` to a device without a song catalog needs `--yes-overwrite-album`:
  the song region is the stock album area, which it overwrites for good.

- Mods have no `--yes-untested` gate: the engine bounds a mod's CPU, heap and library and
  doesn't autostart one that faulted (CONTRACTS §9); the engine image itself is gated.

- The port is found by VID:PID `1209:5370`, or pass `--port`.
- `push` validates the `.sprl` like `sprl_pack.py inspect` before sending anything, writes the
  body from slot byte 512 on, then COMMITs block 0 (header + image bytes 0..255). The device
  hashes the body it reads back and writes the header last, so a cut push leaves an invalid
  slot, never a wrong one. Slot 0 is the installer's by convention (a note is printed).
- `push` of an image whose header sha256 is not in `tools/web/assets/verified.json` (images that
  have run on hardware) prints a warning and stops unless `--yes-untested` is given.
  The studio's device page shows the same "run on hardware" / "untested" per slot.
- `--dry-run` runs the installer's real C core (`apps/installer/src/inst.c` + the launcher's
  `core.c`) through `apps/installer/tests/host.c` on stdin/stdout, on a fake eMMC with the
  measured capacity (7,733,248 blocks). `--sim-state FILE` keeps the fake library between runs;
  `boot` then prints `sim: GPREGRET2=0x83 ...`:

```sh
tools/sprl_install.py --dry-run --sim-state /tmp/card.img push midi.sprl --slot 3
tools/sprl_install.py --dry-run --sim-state /tmp/card.img ls
tools/sprl_install.py --dry-run --sim-state /tmp/card.img boot --slot 3
```

## The command registry, the agent server and the spike runner

The `sprl` commands are thin wrappers over these; [docs/CLI.md](../docs/CLI.md) lists every
command, flag, effect tier and exit code.

- `sprl_commands.py` (`sprl commands list|show|docs`): reads and checks the command registry,
  `web/assets/commands.json`, the one list the CLI, the studio palette and the agent server share.
  `docs` prints docs/CLI.md; `tests/test_cli_doc.py` fails when the checked-in file is stale.
- `sprl_agent.py` (`sprl agent mcp|call|approve|status`): the registry as MCP tools behind a
  fixed policy (dry run by default, device writes only when approved, flashing only after a
  human types ERASE), with an audit log and a 127.0.0.1 control channel for the studio's Agent
  window and the TTY approver. Walkthrough: [docs/tutorials/agent.md](../docs/tutorials/agent.md).
- `sprl_spike.py` (`sprl spike step|selfwrite|log`): the device page's spike day-1 tests over
  the spike's USB serial, for a terminal.

## Tests

```sh
python -m unittest discover tools/tests
```

If `node` is on PATH, `tests/js_harness.js` loads the unmodified mirrored solderless JS (from
the `sp-1` reference library, pinned in `scripts/setup.sh`) and the tests compare CRC-8, COBS, packets and
a full dry-run flash against it. Without node or the reference library, those tests skip locally, but
**fail** when the env var `CI` is set. `test_sprl_install.py` drives the C simulator (needs `cc`: skipped locally without it, fails
under `CI`); its midi end-to-end test skips without `../build/midi`. The installer core's own C
tests: `sh apps/installer/tests/run.sh`. Header layout and constants are checked against
`sdk/include/sprl/abi.h`. Tests that need `../build/{launcher,spike,template,template-sa}` skip
when those aren't built (CI builds them).
