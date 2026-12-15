# Contracts (ABI v1)

The interfaces shared by the launcher, the SDK, apps and host tools. Every component implements
exactly these numbers. Changing one needs a new `abi` value plus a DECISIONS.md entry. All
integers are little-endian.

## 1. Internal flash map (nRF52840, 1 MB, 4 KB pages)

| Name | Start | End (excl) | Size | Owner |
|---|---|---|---|---|
| TE bootloader | 0x00000 | 0x20000 | 128 KB | TE. **Never written.** |
| launcher | 0x20000 | 0x30000 | 64 KB | `launcher/` |
| app slot | 0x30000 | 0xFD000 | 820 KB (0xCD000) | the running image |
| app settings | 0xFD000 | 0xFE000 | 4 KB | the app (Zephyr settings) |
| launcher state | 0xFE000 | 0xFF000 | 4 KB | `launcher/` |
| reserved | 0xFF000 | 0x100000 | 4 KB | **Nobody writes it** (bootloader settings page per feldd; outside the TKT max app size). D-007 |

C constants (`sdk/include/sprl/abi.h`): `SPRL_LAUNCHER_ADDR`, `SPRL_APP_ADDR`,
`SPRL_APP_SIZE`, `SPRL_SETTINGS_ADDR`, `SPRL_LSTATE_ADDR`.

Note: reflashing through the TE bootloader (`0x46` erase) may erase the launcher and its state page. Reinstall the launcher afterwards.

## 2. Handoff

### 2a. Primary channel: GPREGRET2 (D-006, D-010)

A retained register, shown in the field to survive the TE bootloader [research doc, S3].

| GPREGRET2 | Meaning | Written by |
|---|---|---|
| 0x00 | no request | |
| 0x5A | OPEN_MENU | apps (`sprl_exit()`) |
| 0x80 + n | BOOT_SLOT n (n = 0..31, so 0x80..0x9F) | apps |
| 0x5B | LAUNCH: the pre-Zephyr fast path (`soc_early_reset_hook`) jumps to 0x30000 | launcher only |
| 0x5C | REFUSED: the fast path refused LAUNCH (no SREQ or bad vectors); main opens the menu | launcher only |
| 0x5D | FAULT: the SDK fatal error handler, just before its reboot; the launcher opens the menu | SDK only |

Writer: set GPREGRET2, clear RESETREAS, `sys_reboot(SYS_REBOOT_COLD)`.

Reader (launcher): OPEN_MENU, BOOT_SLOT and FAULT count **only after a plain soft reset**:
RESETREAS has SREQ and no other bit except DIF (debugger). RESETREAS accumulates, so SREQ plus
DOG/LOCKUP/OFF/VBUS/RESETPIN is not a request. LAUNCH/REFUSED are honoured whatever RESETREAS
says (the launcher wrote them itself). The launcher clears its own codes (the table) after
reading and leaves any other value for the firmware that wrote it.

Codes other firmwares write, all avoided: 0x3F 0x41 0x49 0x4D 0x53 0x6D (looper WDT culprit),
0xA4-0xAA (chattock), 0xB0-0xB5 (chattock startup stamps) [research doc S3, plus a grep of
the research clones for `GPREGRET2 =`], 0xC0-0xC3 (ours, **apps/spike only**: T2/T3 reset stamps
`GPR2_FILLED/SREQ/WDT/OFF`, `apps/spike/src/main.c`; the spike is a standalone 0x20000 build,
never sent to the launcher, and clears only these after a validated T0 read). **Never touch
GPREGRET** (D-003).

### 2c. RESETREAS at launcher start (D-011, D-012)

Bits [nRF52840 MDK `nrf52840_bitfields.h` POWER_RESETREAS]: 0 RESETPIN, 1 DOG, 2 SREQ, 3 LOCKUP,
16 OFF (wake by GPIO = Function), 17 LPCOMP, 18 DIF, 19 NFC, 20 VBUS (wake by VBUS rising = USB
plug-in). In order:

1. GPREGRET2 = REFUSED (or LAUNCH) → menu, "safe".
2. Soft-reset request (2a) → FAULT: menu, "safe"; OPEN_MENU: menu; BOOT_SLOT n: install n.
3. VBUS set and OFF clear → charge standby: no app, back to SYSTEM_OFF (wake: Function, or USB
   re-plugged).
4. DOG or LOCKUP → menu, "safe".
5. RAM block request (2b), same soft-reset gate.
6. Function + Play held → menu. App slot bootable → app. Else menu.

"Safe" menu: the 60 s idle timeout powers off instead of relaunching the app.

### 2b. Best-effort block (RAM)

Two looper lineages report that the bootloader scrubs RAM on the way through. Read this block if it
is valid, but never depend on it.

The last 256 B of RAM: **0x2003FF00-0x20040000**. Every image (the launcher and every app) must
shrink `sram0` to `0x3FF00` so nothing else ever links there. The SDK board does this.

```c
#define SPRL_HANDOFF_ADDR  0x2003FF00u
#define SPRL_HANDOFF_MAGIC 0x4C525053u   /* "SPRL" */
#define SPRL_ABI           1u

struct sprl_handoff {            /* 64 bytes, packed, LE */
    uint32_t magic;              /* SPRL_HANDOFF_MAGIC */
    uint16_t abi;                /* SPRL_ABI */
    uint16_t size;               /* sizeof(struct sprl_handoff) */
    uint32_t request;            /* app->launcher: 0 none, 1 OPEN_MENU, 2 BOOT_SLOT */
    uint32_t request_arg;        /* slot index for BOOT_SLOT */
    uint32_t image_slot;         /* launcher->app: library slot that was booted, 0xFFFFFFFF = unknown */
    uint32_t boot_reason;        /* launcher->app: copy of RESETREAS seen by the launcher */
    uint64_t volume_off;         /* launcher->app: app's private eMMC byte range; 0/0 in v1 */
    uint64_t volume_len;
    uint32_t boot_count;         /* launcher increments on every boot */
    uint8_t  reserved[16];
    uint32_t crc32;              /* IEEE CRC-32 over bytes [0, 60) */
};
```

If the block is invalid (bad magic or bad crc), the reader treats it as empty.

`sprl_exit()` (SDK): GPREGRET2 = 0x5A (always), also write the RAM block with
`request = OPEN_MENU`, clear RESETREAS, `sys_reboot(SYS_REBOOT_COLD)`. The RAM block is read
only behind the same soft-reset gate as 2a.

## 3. Image file (`.sprl`) = 256-byte header + raw `zephyr.bin`

| Off | Size | Field |
|---|---|---|
| 0 | 8 | magic `"SPRLIMG1"` |
| 8 | 2 | abi (=1) |
| 10 | 2 | header size (=256) |
| 12 | 4 | flags (must be 0) |
| 16 | 4 | load_addr (= 0x30000; images linked elsewhere are rejected) |
| 20 | 4 | image size in bytes (≤ 0xCD000) |
| 24 | 32 | sha256 of the image bytes |
| 56 | 32 | name, UTF-8, NUL-padded |
| 88 | 16 | version string, NUL-padded |
| 104 | 1 | led_icon: bitmask, bit0..3 = Track1..4, bit4..7 = Play1..4 |
| 105 | 147 | reserved, every byte 0 |
| 252 | 4 | crc32 of bytes [0, 252) |

Both the host tools and the launcher reject a header whose flags or reserved bytes aren't 0
(TC-10), so a future flag is never accepted silently by an old reader.

Sanity checks on the image: word 0 = initial SP inside RAM (`0x20000000 < sp ≤ 0x2003FF00`);
word 1 = reset handler, Thumb bit set, inside `[load_addr, load_addr+size)`. The image must also
carry a sealed app tag (§3a) for exactly `image size` bytes.

### 3a. App tag (D-025)

Every image the launcher boots carries this 16-byte struct at **image offset 0x100**, right after
the nRF52840's 64-entry vector table (`struct sprl_app_tag`, `sdk/include/sprl/abi.h`):

| Off (in tag) | Image off | Size | Field |
|---|---|---|---|
| 0 | 0x100 | 4 | magic `"SPRL"` 0x4C525053 |
| 4 | 0x104 | 2 | abi (=1) |
| 6 | 0x106 | 2 | size (=16; tells it from the 64-byte handoff/lstate, D-024) |
| 8 | 0x108 | 4 | image_size: bytes of the image (`zephyr.bin`), `0x110 < image_size ≤ 0xCD000` |
| 12 | 0x10C | 4 | crc32 (IEEE, = `zlib.crc32`/`crc32_ieee`) of image bytes `[0, image_size)` with this field read as 0 |

- **Emitted** by the SDK for every build with `CONFIG_SPRL` (board `sp1`, with or without
  `-S sp1-standalone`): `sdk/lib/sprl/tag.c` + `tag.ld` (`ROM_START`, after the vectors), magic/abi/
  size filled, image_size = crc32 = 0.
- **Sealed** after the link by `tools/sprl_pack.py seal build/<x>/zephyr/zephyr.bin`, which the
  SDK adds as a post-build command: `sprl build` output (`zephyr.bin`, `.hex`, `.elf`) is already
  sealed. The seal fails the build if the tag is not at 0x100. `sprl_pack.py pack` and
  `sprl_bundle.py` seal again (idempotent) and refuse an image without a tag; `inspect`, the
  bundle check and the web installer refuse a stale seal.
- **Checked** by the launcher on every boot (§5) and by an install before anything is erased.
  The launcher's fast path (second pass) still checks only the vectors: main() checked the tag
  one reset earlier.

## 4. eMMC image library

- The library is the last **64 MiB** of the eMMC user area:
  `lib_start = capacity_bytes - 64 MiB` (capacity comes from EXT_CSD SEC_COUNT × 512).
  Measured SEC_COUNT is 7,733,248 blocks (3,959,422,976 B), so lib_start = block 7,602,176 [research doc, S5].
  Safe from stock albums, sp1-midi, marc-looper, usb-audio and feldd. **Not** safe from chattock
  Tape Looper 4.x (FAT32 to the end of the card); that firmware is unsupported.
- 32 slots of 1 MiB each. Slot `i` starts at `lib_start + (i+1) MiB`; MiB 0 is reserved.
- A slot is valid if its header passes the launcher's check (`lk_header_ok`, §3): magic, abi,
  hdr_size 256, flags 0, reserved 0, load_addr 0x30000, 8 < image_size ≤ 0xCD000, crc32. There
  is no separate index: the launcher scans 32 headers.
- Slot `i` = block 0: the 256-byte §3 header + image bytes 0..255; image byte `k` at slot byte
  `256 + k`. Bytes past the image are don't-care (the launcher treats them as 0xFF).
- Only the **installer** app (`apps/installer`, §6) writes the library, only inside the 32
  slots, body first and header last. The launcher only reads it. Other apps must never write there.
- **Slot 0 holds the installer** by convention, so the launcher menu can always get back to it
  (Track 1 in the menu's first row). `sprl_install.py push --slot 0` prints a note for an
  image whose name doesn't contain "installer"; nothing enforces it.

## 5. Launcher state page (0xFE000)

```c
struct sprl_lstate {             /* first 64 bytes of the page */
    uint32_t magic;              /* "SPRL" 0x4C525053 */
    uint16_t abi; uint16_t size;
    uint32_t selected_slot;      /* library slot to boot by default */
    uint8_t  app_sha256[32];     /* sha256 of what is currently in the app slot */
    uint32_t swap_count;         /* flash wear tracking */
    uint32_t reserved[3];        /* launcher-private: [0] = image size (= the app tag's),
                                    [1] = 0x444E4550 "PEND" while an install is copying, else 0 */
    uint32_t crc32;              /* crc32_ieee over [0, 60) XOR 0x5A5A5A5A; struct = 64 bytes */
};
```

The lstate shares its magic with the §2b handoff block, and the layouts match (64 B, crc at 60),
so the lstate crc is XORed with `SPRL_LSTATE_CRC_XOR` 0x5A5A5A5A. A block sealed as one type
never validates as the other (D-024).

Install order (crash-safe, D-013):

1. Read the slot image from the eMMC (every block CRC16-checked) and hash it. It must equal the
   header sha256, and its app tag (§3a) must be valid for exactly the header's image size
   (`-ENOEXEC` otherwise), or the install stops with nothing written.
2. Write lstate: target sha + size, PENDING. Read it back.
3. Erase page 0 (the vector table). Copy pages 1..N-1 (each read back), then page 0 bytes 8..,
   then its two vector words last.
4. Hash the flash: it must equal the header sha256.
5. Rewrite lstate with PENDING cleared. Read it back.

Already installed (valid lstate, not PENDING, same size and sha, and the flash hashes to it):
only `selected_slot` is rewritten.

At boot (D-025, replaces D-013's vectors-only rule), on every launcher pass 1:

- always: a valid app tag at 0x30100 (§3a), i.e. the crc32 of the whole image, and sane vectors
  inside the tag's image_size. The crc is fed to the WDT every 4 KB (D-014). Cost ≈ 8 cycles/byte
  at 64 MHz: ~25 ms for 200 KB, ~105 ms for a full 820 KB slot (estimate, D-025).
- valid lstate: also PENDING clear and lstate size == the tag's image_size.
- no or invalid lstate: the tag is enough (an app flashed another way: bundle, debugger).
  Leftover stock TE code or garbage at 0x30000 has no tag → menu (FW-15).

Anything else → menu; a crash-safe install never boots a half image. A power cut before step 2
leaves the old app; between 2 and 5 the device opens the menu; during 5 it leaves no lstate and
a verified, tagged image. Flash corrupted later, or a partial page-0 erase that kept the vectors
plus a lost lstate, fails the crc → menu (the D-013 ceiling, closed).

**Adopted** (D-017, D-025): "the app slot holds an image the launcher did not install; trust its
app tag". lstate size = the tag's image_size, `app_sha256` = 0, `selected_slot` = 0xFFFFFFFF,
`swap_count` kept; then checked like any lstate. Written only by the menu gesture "boot app slot
as-is" (hold Play, then hold Function 3 s, inside the menu), and only if the slot passes the
no-lstate boot check (tag + vectors). It fixes a stale lstate (an old record, or PENDING) after a
bundle flash. An install over an adopted lstate always does the full copy (sha 0 never matches).
(Before D-025, adopted was size = 0; such a record now fails the size match and needs the
gesture again.)

## 6. Installer protocol (USB CDC ACM)

The installer app (`apps/installer`, linked at 0x30000, kept in library slot 0) enumerates as
USB CDC ACM **1209:0006** (pid.codes test range; 1209:0001 = apps/midi, 1209:0005 = spike),
product "sp-1ral installer". Host side: `tools/sprl_install.py` (later a WebSerial page).
Baud and line settings are ignored, and so are the control lines: the device never reads DTR
or RTS (`apps/installer/src/main.c`; Zephyr's `usbd_cdc_acm.c` doesn't gate TX on DTR), so a host
need not assert DTR. Request/response, one at a time; the device never sends unsolicited data.

**Frame:** COBS(packet) followed by one 0x00. Standard COBS (254-byte blocks). An empty
frame (0x00 alone) is ignored, so a host can send 0x00 to resync.

**Host rules** (D-019): at session start send 0x00 (it ends any partial frame the device
holds: an earlier run that died mid-WRITE, a ModemManager `AT` probe), then **must** read and
drop input for at least 0.3 s before the first command (`sprl_install.py` `Link.resync` and
`tools/web/sprl.js` `RESYNC_DRAIN_MS` both use exactly 0.3 s; the device polls its input every
~1 ms). Anything older that arrives after the drain is removed by the discard rule below. Use seq 1..65535 (the
device answers frames it can't decode with seq 0). A host **must discard** every response
whose cmd or seq doesn't answer the request in flight (a late answer to a request that timed
out, a seq-0 answer to junk, a frame failing COBS/crc32) and keep reading until its timeout.

**Packet** (decoded, little-endian):

| Off | Size | Request | Response |
|---|---|---|---|
| 0 | 1 | cmd | cmd \| 0x80 |
| 1 | 1 | 0 | status |
| 2 | 2 | seq (any) | seq of the request |
| 4 | n | payload | payload (only when status = 0) |
| 4+n | 4 | crc32 (IEEE, = zlib.crc32) of bytes [0, 4+n) | same |

A request is at most 4 + 8 + 4096 + 4 = 4112 bytes. A **response** can be larger: LIST is
4 + 8224 + 4 = 8232 bytes decoded (`INST_RESP_MAX`), up to 8232 + 8232/254 + 2 = 8266 bytes on
the wire with the COBS overhead and the 0x00 (`INST_OUT_MAX`). A host must accept frames of at
least that size; don't size the receive buffer from the request limit. An undecodable or
oversize frame gets a status-1 response with cmd 0x80 and seq 0.

**Commands** (slot = u8 0..31 followed by 3 pad bytes):

| cmd | Name | Request payload | Response payload |
|---|---|---|---|
| 0x01 | INFO | — | u16 abi, u16 proto (=1), u32 capacity_blocks (0 = no usable card), u32 lib_start (block), u8 slots (32), u8 0, u16 max_data (4096), char version[16] (ASCII, NUL-padded; see below) = 32 B |
| 0x02 | LIST | — | 32 × (u8 valid, 256 B slot header as stored) = 8224 B. valid = the launcher's header check (`lk_header_ok`) |
| 0x03 | WRITE | slot, u32 offset, data (1..4096 B) | — |
| 0x04 | COMMIT | slot, 512 B = the slot's block 0 (header + image bytes 0..255, 0xFF-padded) | — |
| 0x05 | ERASE | slot | — |
| 0x06 | BOOT | slot | — |
| 0x07 | EXIT | — | — |

- **INFO** `version`: the installer's version string (`INST_VERSION`, today `"0.1.0"`), copied
  into a zeroed 16-byte field, so it is NUL-padded. A host strips trailing NULs and must also
  accept 16 characters with no NUL.
- **WRITE**: `offset` = byte offset in the slot; multiple of 512, ≥ 512 (block 0 is COMMIT's),
  and the whole 512-rounded write inside the slot. A short last block is padded with 0xFF.
  The device remembers **one** "open" slot (`open_slot`, RAM; none at start) whose header it
  has already invalidated. A WRITE to any other slot first invalidates that slot's header
  (block 0 ← zeros, read back; the WRITE fails with status 5 unless the header no longer
  passes) and makes it the open slot. The open state is global, not per slot, and it is
  cleared (no slot open) by:
  - an ERASE of **any** slot (card present, well-formed request, slot 0..31), before the erase runs, whatever
    its result;
  - a COMMIT of **any** slot that got past the header and sha256 checks, whatever the write's
    result. A COMMIT refused with status 3, 6, 7 or 8, or failing with 5 while reading the body
    back, leaves the open slot unchanged.

  So after COMMIT or ERASE of slot A, the next WRITE to slot B (or A) invalidates again; a
  WRITE to B in between also closes A. INFO, LIST, BOOT and EXIT don't change it.
- **COMMIT**: the header must pass the launcher's check (§3: magic, abi, size, crc32, flags and
  reserved 0, load_addr 0x30000, 8 < size ≤ 0xCD000). The device reads the body back from the
  eMMC, hashes image bytes 0..size-1 (the first 256 from the COMMIT payload) and compares the
  header sha256, and checks the §3a app tag over the same bytes (status 10 if it fails, the
  launcher's install rule, R3-02); only then it writes block 0 and reads it back. **The header is written last**,
  so a half-written slot is never valid. A COMMIT that fails after the hash check may still
  have left its (correct) header on the card; the next WRITE invalidates it again.
- **ERASE**: block 0 ← zeros, read back; fails (status 5) unless the header no longer passes.
- **BOOT**: the slot must be valid. After the response: eMMC off, RAM block request BOOT_SLOT,
  GPREGRET2 = 0x80 + slot (§2a), RESETREAS cleared, cold reboot; the launcher installs the slot.
- **EXIT**: after the response, `sprl_exit()` (GPREGRET2 = 0x5A, launcher menu).

**Status:** 0 OK, 1 bad packet (crc32/COBS/length/status byte ≠ 0), 2 unknown command, 3 bad
argument, 4 write guard refused, 5 eMMC I/O error, 6 no usable eMMC (init failed or ≤ 128 MiB),
7 bad header, 8 sha256 mismatch, 9 slot is empty, 10 no valid app tag (COMMIT: the body has
no valid §3a app tag for exactly `image_size`, the launcher's install rule; header not written;
R3-02).

**Write guard** (`inst_write_ok`, every eMMC write goes through it): only blocks in
`[lib_start + 1 MiB, lib_start + 33 MiB)` (the 32 slots), so never below `lib_start`, never
library MiB 0, never past the card capacity; card > 128 MiB. Behind it, the driver refuses
any write outside the window the installer sets once at init to the same 32 slots
(`sprl_emmc_set_write_window`, D-020).

**eMMC writes** (`sdk/lib/sprl/emmc.c`, `CONFIG_SPRL_EMMC_WRITE`, default n): CMD24
single block, CRC16 sent, CRC status token checked ("010"), busy + CMD13 until TRAN. After a
failed try, CMD13 until the card has left RCV/PRG, and a retry (3 tries) only from TRAN.
Untested on hardware.

**Device time bounds** (worst case, wall clock; host timeouts = bound + margin,
`sprl_install.py timeout_for`, margin 5 s):

| | Bound |
|---|---|
| one block written (`SPRL_EMMC_WRITE_BLOCK_MAX_MS`, all tries + recovery) | 1.5 s |
| one block read (`SPRL_EMMC_READ_BLOCK_MAX_MS`, 3 tries) | 0.8 s |
| WRITE (invalidate + read-back + ≤ 8 blocks) | 9 × 1.5 + 0.8 = 14.3 s |
| ERASE | 1.5 + 0.8 = 2.3 s |
| COMMIT (body read-back + header write + read-back) | ⌈size/512⌉ × 0.8 + 2.3 s |
| LIST | 32 × 0.8 = 25.6 s |
| INFO, BOOT, EXIT | ≤ 0.8 s |

A healthy card is far faster; the bounds are for a card that times out every try. The
installer's main thread feeds the WDT (~5 s): a host that stops reading mid-response ends in
a WDT reset (launcher menu, D-011), not a hung device.

How often a host reads is informative, not normative: both hosts wait at most 0.2 s per read
(`sprl_install.py` serial timeout, and its simulator's `select`; `sprl.js` `POLL_MS`). Any interval works as
long as the host keeps reading while a response is pending (a gap near the ~5 s WDT can reset
the device mid-response) and honours the per-command timeouts above.

## 7. Sim bridge (native_sim, snippet `sp1-sim`)

Build any SDK app with `-b native_sim/native/64 -S sp1-sim`. The snippet gives the sp1
devicetree labels on Zephyr emulators (gpio-emul, adc-emul) plus the `sprl,pwm-sim` LED model,
and adds the node `sprl,sim-bridge`, which sets `CONFIG_SPRL_SIM`. Code:
`sdk/lib/sprl/sim/` (host side in `sprl_sim_bottom.c`). Proto version 1 (D-036).

**Options** (of `zephyr.exe`, next to native_sim's own `--no-rt`, `--stop_at=<s>`, `-testargs`):

| Option | Default | Meaning |
|---|---|---|
| `--sprl-dir=<path>` | `$SPRL_SIM_DIR`, else `./sprl-sim` | sim dir, created if missing |
| `--sprl-resetreas=<hex>` | `0x4` (SREQ) | what `sprl_reset_reason()` returns |
| `--sprl-wdt=on\|off` | `on` | the TE bootloader's watchdog runs: 5000 ms without a feed = exit 12 |
| `--sprl-stop-feed-at=<ms>` | none | test hook: feeds after that sim time are ignored, so exit 12 comes 5000 ms after the firmware's last feed up to then |
| `--sprl-wait` | off | boot only once a client has connected and sent its first line |

Numbers must be non-empty, whole, non-negative and in range (`--sprl-resetreas` ≤ 0xFFFFFFFF);
a bad value exits non-zero with a message before the sim dir is touched. The socket path
length is checked before anything is created.
Tests and CI run with `--no-rt` (the default is real-time pacing) and time everything by `t`.

**Sim dir files:**
- `handoff.bin`, 257 B: bytes 0-255 = the §2b RAM block (struct at offset 0), byte 256 =
  GPREGRET2. Read at start; written at exit only if it was read (a refused start leaves it
  alone). GPREGRET2 always carries over (retained register). The RAM block carries over only
  the soft resets, exit 10 (`sprl_exit()`) and 13 (fault reboot); exits 0, 11 and 12 write
  bytes 0-255 as zeros (power-off loses RAM; after a WDT reset it is not counted on, §2b).
- `emmc.img`: sparse, 7,733,248 × 512 B (§4 SEC_COUNT, so lib_start = 7,602,176), resized to
  that if it differs. `sprl/emmc.h` works on it; the write window is enforced as in `emmc.c`
  (D-020): no window = every write refused, outside it = `-EPERM`, nothing written.
- `bridge.sock`: the bridge, a Unix stream socket. Path over 100 bytes: the sim refuses to
  start. Removed at exit.

**Exit codes:** 0 clean (`--stop_at`), 10 EXIT (`sprl_exit()`), 11 POWEROFF (`sprl_poweroff()`),
12 WDT, 13 FAULT (kernel fatal error, e.g. `k_oops()`, a failed `__ASSERT`). A runner counts a
signal (SIGSEGV, SIGBUS, ...) as FAULT too. Before 10-13 the bridge sends `{"t":..,"exit":<code>}`.
There is no sim reboot: the runner starts the executable again (`handoff.bin` carries the
state; pass `--sprl-resetreas`).
Limits: only kernel-detected faults reach 13; no stack guard (posix has no MPU); a thread
that spins without sleeping stops sim time; `SPRL_HANDOFF` (fixed address) is not mapped, use
`sprl_handoff_read()`; a direct `sys_reboot()` hangs (posix stub), use `sprl_exit()`.

**Protocol:** JSON, one object per line, `\n`-terminated. One client at a time: a new
connection replaces the old one, and the old one's unfinished line is dropped. On connect the
sim sends `{"hello":"sprl-sim","proto":1}`. Every other sim line has `"t"` = `k_uptime_get()`,
sim ms. The sim never waits for the client: a client that stops reading until the socket
buffer is full is disconnected (warning on stderr) and the sim runs on.

Inputs (client to sim). Any input may carry `"at":<sim ms>`: it is applied at the first bridge
poll (once per kernel tick, 10 ms) with uptime ≥ `at`. Each poll first applies the waiting
lines now due, then reads new lines; so due lines go in arrival order. No `at`, or `at`
passed: applied when read. At most 32 lines wait, each under 120 B. A line over 511 B gets
one `long` error and is discarded up to its `\n`.

| Line | Effect |
|---|---|
| `{"key":K,"down":true\|false}` | K = `track_1`..`track_4`, `play`, `rwd`, `fwd`, `vol_down`, `vol_up`, `fn` |
| `{"fader":1..4,"v":0..1}` | raw `round(v*4080)` on ADC ch 3, 6, 2, 7 (`zephyr,user` fader1..4) |
| `{"batt_mv":mV}` | ch 4 at that pin voltage, 0..3300 (the divider is not modelled) |
| `{}` | no-op (e.g. the first line after `--sprl-wait`) |

Ladder keys: ch 0 (`adc_keys_track`: tracks + play) and ch 1 (`adc_keys_transport`). For the
keys held on a channel the bridge takes the threshold listed in the `press-thresholds-mv` of
exactly those keys (first match in key order, then list order); all up = 0 mV. T1+T4 = 1178 mV.
No such threshold: reply `{"t":..,"err":"combo","keys":[...]}` and the change is not applied.
The level is written with `adc_emul_const_raw_value_set(raw = ceil(mv*4096/3300))`, which
`adc_raw_to_millivolts()` (gain 1/4, VDD/4 = 825 mV, 12 bit) turns back into exactly `mv`.
`adc_keys_transport` is disabled on sp1 and in the snippet, so rwd/fwd/vol keys set the level
but give no key events unless the app enables the node.
`fn` = `gpio_emul_input_set(gpio0, 27, down ? 0 : 1)` (active low); while held it stays low
even when the firmware reconfigures the pin with its pull-up.

Outputs (sim to client):

| Line | When |
|---|---|
| `{"t":..,"led":L,"pulse":P,"period":N}` | an LED's PWM changes; L = `play_1`..`play_4`, `track_1`..`track_4`; 16 MHz cycles, duty = P/N |
| `{"t":..,"input":C,"v":0\|1}` | the firmware's input subsystem reports key C (`INPUT_KEY_*`) |
| `{"t":..,"wdt":1}` | a watchdog feed that counts (`--sprl-wdt=on`, not after `--sprl-stop-feed-at`); the first, at boot, is the bootloader starting it |
| `{"t":..,"exit":code}` | just before exit 10-13 |
| `{"t":..,"err":E}` | E = `bad` (unparsed), `key` (unknown key), `combo`, `full` (32 waiting), `long` (line over 511 B) |

Host harness: `tests/sim/simlib.py` (stdlib); checks: `tests/sim/run.sh`.

## 8. Crash dump

To be written by WP2.

## 9. Mod file (`.sprlmod`)

To be written by WP5.

## 10. Catalog (`catalog.json`)

To be written by WP6.
