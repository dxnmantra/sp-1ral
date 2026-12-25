# Contracts (ABI v1)

The interfaces shared by the launcher, the SDK, apps and host tools. Every component implements
exactly these numbers. Changing one needs a new `abi` value. All
integers are little-endian.

## 1. Internal flash map (nRF52840, 1 MB, 4 KB pages)

| Name | Start | End (excl) | Size | Owner |
|---|---|---|---|---|
| TE bootloader | 0x00000 | 0x20000 | 128 KB | TE. **Never written.** |
| launcher | 0x20000 | 0x2F000 | 60 KB | `launcher/` (code; the linker caps it here) |
| launcher state | 0x2F000 | 0x30000 | 4 KB | `launcher/` (last page of the 64 KB launcher region) |
| app slot | 0x30000 | 0xFD000 | 820 KB (0xCD000) | the running image |
| app settings | 0xFD000 | 0xFE000 | 4 KB | the app (Zephyr settings) |
| unowned | 0xFE000 | 0xFF000 | 4 KB | **Nobody writes it.** Held `f0070000` then 0xFF on a unit no sp-1ral launcher had run on; owner unknown (possibly the TE bootloader). Earlier launchers kept their state here. |
| reserved | 0xFF000 | 0x100000 | 4 KB | **Nobody writes it** (bootloader settings page per feldd; outside the TKT max app size). |

C constants (`sdk/include/sprl/abi.h`): `SPRL_LAUNCHER_ADDR`, `SPRL_APP_ADDR`,
`SPRL_APP_SIZE`, `SPRL_SETTINGS_ADDR`, `SPRL_LSTATE_ADDR` (= 0x2F000, the launcher's
`LK_LSTATE_ADDR` in `launcher/src/core.h`). The launcher image links into 0x20000-0x2F000
(`launcher/boards/sp1.overlay`), so its code can never grow into its state page.

Note: reflashing through the TE bootloader (`0x46` erase) may erase the launcher and its state page. Reinstall the launcher afterwards.
A bundle (`tools/sprl_bundle.py`) pads the launcher with 0xFF to 0x30000, so it leaves no lstate
(the launcher then trusts the app tag, §5).

## 2. Handoff

### 2a. Primary channel: GPREGRET2

A retained register. Measured on hardware through the TE bootloader: it survives a soft
reset and SYSTEM_OFF, and is **lost on a WDT reset** (reads 0x00). A WDT reset is therefore
recognized by RESETREAS.DOG alone (§2c), never by a GPREGRET2 code.

| GPREGRET2 | Meaning | Written by |
|---|---|---|
| 0x00 | no request | |
| 0x5A | OPEN_MENU | apps (`sprl_exit()`) |
| 0x80 + n | BOOT_SLOT n, n = 0..31 (0x80..0x9F) | apps |
| 0xD0 + (n - 32) | BOOT_SLOT n, n = 32..63 (0xD0..0xEF) | apps |
| 0x5B | LAUNCH: the pre-Zephyr fast path (`soc_early_reset_hook`) jumps to 0x30000 | launcher only |
| 0x5C | REFUSED: the fast path refused LAUNCH (no SREQ or bad vectors); main opens the menu | launcher only |
| 0x5D | FAULT: the SDK fatal error handler, just before its reboot; the launcher opens the menu | SDK only |

Writer: set GPREGRET2, clear RESETREAS, `sys_reboot(SYS_REBOOT_COLD)`.

Reader (launcher): OPEN_MENU and BOOT_SLOT count **only after a plain soft reset**:
RESETREAS has SREQ and no other bit except DIF (debugger). RESETREAS accumulates, so SREQ plus
DOG/LOCKUP/OFF/VBUS/RESETPIN is not a request. FAULT counts with SREQ set, whatever else is
(a crash always ends in the safe menu). LAUNCH/REFUSED are honored whatever RESETREAS
says (the launcher wrote them itself). The launcher clears its own codes (the table) after
reading and leaves any other value for the firmware that wrote it.

BOOT_SLOT is split in two ranges so it skips the chattock codes below; encode and decode only
with `sprl_gpregret2_boot_slot()` / `sprl_gpregret2_slot()` (`sprl/abi.h`).

Codes other firmwares write, all avoided: 0x3F 0x41 0x49 0x4D 0x53 0x6D (looper WDT culprit),
0xA4-0xAA (chattock), 0xB0-0xB5 (chattock startup stamps) [a grep of
those firmwares' sources for `GPREGRET2 =`], 0xC0-0xC3 (ours, **apps/spike only**: T2/T3 reset stamps
`GPR2_FILLED/SREQ/WDT/OFF`, `apps/spike/src/main.c`; the spike is a standalone 0x20000 build,
never sent to the launcher, and clears only these after a validated T0 read). **Never touch
GPREGRET**.

Also avoided: 0x7E and 0x1A. CircuitPython's nRF bootloader DFU magic is 16-bit,
`GPREGRET | GPREGRET2 << 8 == 0x7EB3`, and a reported TE value 0x1A96 has the same shape, so a
bootloader may read GPREGRET2 as a high byte. Unverified for the TE bootloader; "the bootloader
leaves GPREGRET2 alone" is not established. `launcher/src/core.c` BUILD_ASSERTs that no launcher
code (OPEN_MENU, LAUNCH, REFUSED, FAULT, either BOOT_SLOT range) equals either value.

### 2c. RESETREAS at launcher start

Bits [nRF52840 MDK `nrf52840_bitfields.h` POWER_RESETREAS]: 0 RESETPIN, 1 DOG, 2 SREQ, 3 LOCKUP,
16 OFF (wake by GPIO = Function), 17 LPCOMP, 18 DIF, 19 NFC, 20 VBUS (wake by VBUS rising = USB
plug-in). In order:

1. GPREGRET2 = REFUSED (or LAUNCH) → menu, "safe".
2. DOG or LOCKUP, or GPREGRET2 = FAULT with SREQ → menu, "safe". Before VBUS, so a crash during
   a charge wake is not forgotten. Covers the SDK dead-man (Function held 8 s forces a WDT
   reset): DOG alone decides, since GPREGRET2 reads 0 after a WDT reset.
   Also power loss: no bit set (DIF aside) = power-on or brownout reset, i.e. the battery was
   unplugged or ran flat. GPREGRET2 and RAM don't survive it, so the launcher can't tell whether
   an app was cut off mid-run and treats it as unclean. A Function wake (OFF), a USB wake (VBUS)
   and a soft reset (SREQ, incl. the TE bootloader's reset after a flash) all set a bit and are
   not affected. Side effect: after the battery runs completely flat or is unplugged, the
   launcher opens its menu instead of the last app.
3. Soft-reset request (2a) → OPEN_MENU: menu; BOOT_SLOT n: install n.
4. VBUS set and OFF clear → charge standby: no app, back to SYSTEM_OFF (wake: Function, or USB
   re-plugged).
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
    uint32_t boot_reason;        /* launcher->app: RESETREAS seen by the launcher; bit 31 = SPRL_BOOT_FAULT */
    uint64_t volume_off;         /* launcher->app: app's private eMMC byte range; 0/0 in v1 */
    uint64_t volume_len;
    uint32_t boot_count;         /* launcher increments on every boot */
    uint8_t  reserved[16];
    uint32_t crc32;              /* IEEE CRC-32 over bytes [0, 60) */
};
```

If the block is invalid (bad magic or bad crc), the reader treats it as empty.

`boot_reason` bit 31 (`SPRL_BOOT_FAULT`, not a RESETREAS bit): the launcher sets it when the reset
was the SDK fatal handler's (GPREGRET2 = FAULT with SREQ, §2a). Under a launcher that sets it, SREQ
without it is an exit or another soft reset; an older launcher never sets it, so there SREQ is either.

`sprl_exit()` (SDK): GPREGRET2 = 0x5A (always), also write the RAM block with
`request = OPEN_MENU`, clear RESETREAS, `sys_reboot(SYS_REBOOT_COLD)`. The RAM block is read
only behind the same soft-reset gate as 2a. `sprl_boot_slot(n)` (SDK) is the same with
GPREGRET2 = the BOOT_SLOT code of n and `request = BOOT_SLOT`, `request_arg = n`.

### 2d. Console boot line

An app built with `CONFIG_SPRL_CONSOLE_BOOT` (SDK, opt-in) takes one line on its console (the
USB CDC ACM port, VID 0x2fe3) and then runs `sprl_boot_slot(n)`: its exit hook, then the
launcher installs and runs slot n (§2c step 3). No launcher change: it is an ordinary
BOOT_SLOT request.

```
sprl:boot-slot <n> <crc>\n
```

- `<n>`: 0..63, decimal, no leading zeros. `<crc>`: 8 lowercase hex digits of the IEEE
  CRC-32 (`zlib.crc32`, `crc32_ieee`) of the text before its space, `sprl:boot-slot <n>`.
  Slot 0 = `sprl:boot-slot 0 02757389`.
- Ends at `\r` or `\n`; ASCII 0x20..0x7E only; at most 32 bytes. Any other byte, a longer
  line or any difference (a space, case, a leading zero, the crc) spoils the line up to its
  end, and nothing happens. Senders write `\n` first, to end whatever came before.
- The kit polls the console every 50 ms and drains up to 256 bytes a poll (it never stalls the
  host's writes); any app state, never gated (like the restart gesture). The app must not
  read the console itself.
- Host: `tools/sprl_install.py to-installer` (slot 0), or `--from-app` on any installer
  command. It writes to the tty without changing its settings, so a console logger can hold
  it open.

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
| 104 | 1 | led_icon: bitmask, bit0..3 = Track1..4 (left to right), bit4..7 = Play1..4 (top to bottom: Play 1 = P1.13, Play 4 = P0.01) |
| 105 | 147 | reserved, every byte 0 |
| 252 | 4 | crc32 of bytes [0, 252) |

Both the host tools and the launcher reject a header whose flags or reserved bytes aren't 0, so a future flag is never accepted silently by an old reader.

Sanity checks on the image: word 0 = initial SP inside RAM (`0x20000000 < sp ≤ 0x2003FF00`);
word 1 = reset handler, Thumb bit set, inside `[load_addr, load_addr+size)`. The image must also
carry a sealed app tag (§3a) for exactly `image size` bytes.

### 3a. App tag

Every image the launcher boots carries this 16-byte struct at **image offset 0x100**, right after
the nRF52840's 64-entry vector table (`struct sprl_app_tag`, `sdk/include/sprl/abi.h`):

| Off (in tag) | Image off | Size | Field |
|---|---|---|---|
| 0 | 0x100 | 4 | magic `"SPRL"` 0x4C525053 |
| 4 | 0x104 | 2 | abi (=1) |
| 6 | 0x106 | 2 | size (=16; tells it from the 64-byte handoff/lstate) |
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
  Measured SEC_COUNT is 7,733,248 blocks (3,959,422,976 B), so lib_start = block 7,602,176 [chattock maintenance425 main.c:134-140].
  Safe from stock albums, sp1-midi, marc-looper, usb-audio and feldd. **Not** safe from chattock
  Tape Looper 4.x (FAT32 to the end of the card); that firmware is unsupported.
- 64 slots of 1 MiB each, the whole library. Slot `i` (0..63) starts at `lib_start + i MiB`;
  slot 63 ends at the end of the card.
- A slot is valid if its header passes the launcher's check (`lk_header_ok`, §3): magic, abi,
  hdr_size 256, flags 0, reserved 0, load_addr 0x30000, 8 < image_size ≤ 0xCD000, crc32. There
  is no separate index: the launcher scans 64 headers.
- Slot `i` = block 0: the 256-byte §3 header + image bytes 0..255; image byte `k` at slot byte
  `256 + k`. Bytes past the image are don't-care (the launcher treats them as 0xFF).
- Only the **installer** app (`apps/installer`, §6) writes the library, only inside the 64
  slots, body first and header last. The launcher only reads it. Other apps must never write there.
- **Slot 0 holds the installer** by convention, so the launcher menu can always get back to it
  (Track 1 in the menu's first row). `sprl_install.py push --slot 0` prints a note for an
  image whose name doesn't contain "installer"; nothing enforces it.

## 5. Launcher state page (0x2F000)

The last 4 KB page of the launcher region; only the launcher writes it. Older launchers kept it
at 0xFE000; that page is never read or written now (no migration: with no lstate the app tag
decides, as after a bundle flash).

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
never validates as the other.

Install order (crash-safe):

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

At boot, on every launcher pass 1:

- always: a valid app tag at 0x30100 (§3a), i.e. the crc32 of the whole image, and sane vectors
  inside the tag's image_size. The crc is fed to the WDT every 4 KB. Cost ≈ 8 cycles/byte
  at 64 MHz: ~25 ms for 200 KB, ~105 ms for a full 820 KB slot (estimate).
- valid lstate: also PENDING clear and lstate size == the tag's image_size.
- no or invalid lstate: the tag is enough (an app flashed another way: bundle, debugger).
  Leftover stock TE code or garbage at 0x30000 has no tag → menu.

Anything else → menu; a crash-safe install never boots a half image. A power cut before step 2
leaves the old app; between 2 and 5 the device opens the menu; during 5 it leaves no lstate and
a verified, tagged image. Flash corrupted later, or a partial page-0 erase that kept the vectors
plus a lost lstate, fails the crc → menu.

**Adopted**: "the app slot holds an image the launcher did not install; trust its
app tag". lstate size = the tag's image_size, `app_sha256` = 0, `selected_slot` = 0xFFFFFFFF,
`swap_count` kept; then checked like any lstate. Written only by the menu gesture "boot app slot
as-is" (hold Play, then hold Function 3 s, inside the menu), and only if the slot passes the
no-lstate boot check (tag + vectors). It fixes a stale lstate (an old record, or PENDING) after a
bundle flash. An install over an adopted lstate always does the full copy (sha 0 never matches).
(Older launchers wrote an adopted record with size = 0; such a record now fails the size match and needs the
gesture again.)

## 6. Installer protocol (USB CDC ACM)

The installer app (`apps/installer`, linked at 0x30000, kept in library slot 0) enumerates as
USB CDC ACM **1209:5370** (pid.codes, requested in pidcodes#1462; 1209:0001 = apps/midi and ericlewis's sp1-midi, the same ID, and 1209:0005 = spike are pid.codes test PIDs),
product "sp-1ral installer". Host side: `tools/sprl_install.py` (later a WebSerial page).
Baud and line settings are ignored, and so are the control lines: the device never reads DTR
or RTS (`apps/installer/src/main.c`; Zephyr's `usbd_cdc_acm.c` doesn't gate TX on DTR), so a host
need not assert DTR. Request/response: one at a time, except that from proto 7 a host may keep
**two** write requests in flight (below); the device answers every request in order and never
sends unsolicited data.

**Frame:** COBS(packet) followed by one 0x00. Standard COBS (254-byte blocks). An empty
frame (0x00 alone) is ignored, so a host can send 0x00 to resync.

**USB transfers** (proto 8, installer 0.9.0+): the device receives in 1 KiB USB OUT
transfers, and a transfer ends only when it is full or on a short packet (< 64 bytes). So a
host writes each frame in one write and, when the frame's length on the wire (COBS bytes + its
0x00) is a multiple of 64, appends one more 0x00: the last packet is then short and the device
gets the whole frame at once; the extra 0x00 is an empty frame and is ignored. Without it the
frame's last bytes wait on the device until more data comes, and the request times out. A host
pads only once INFO has said proto ≥ 8 (`sprl_install.py` and `sprl.js` `Link` post); INFO
itself and the session's resync 0x00 are short frames.

**Host rules**: at session start send 0x00 (it ends any partial frame the device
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

A request is at most 4 + 8 + 16384 + 4 = 16400 bytes (`INST_REQ_MAX`; SONG_WRITE and CAT_WRITE
carry up to 16 KiB; before proto 4: 4 + 8 + 4096 + 4 = 4112). A **response** can be larger: LIST is
4 + 16448 + 4 = 16456 bytes decoded (`INST_RESP_MAX`), up to 16456 + 16456/254 + 2 = 16522 bytes on
the wire with the COBS overhead and the 0x00 (`INST_OUT_MAX`). A host must accept frames of at
least that size; don't size the receive buffer from the request limit. STATUS is 4 + 20 + 4 = 28
bytes decoded, MOD_LIST 4 + 1455 + 4 = 1463, REGION_READ and STORE_READ at most 4 + 16384 + 4 = 16392. An undecodable or
oversize frame gets a status-1 response with cmd 0x80 and seq 0.

**Commands** (slot = u8 0..63 followed by 3 pad bytes; mod slot = u8 0..14 followed by 3 pad bytes):

| cmd | Name | Request payload | Response payload |
|---|---|---|---|
| 0x01 | INFO | — | u16 abi, u16 proto (=9; 8 = installer 0.9.x, no JAM_COMMIT; 7 = installer 0.8.x, 64-byte USB transfers (no frame padding), STATS without the phase flag; 6 = installer 0.7.x, no request window, STATS without the CPU flag; 5 = installer 0.6.x, no STATS; 4 = installer 0.5.x, no STORE_*; 3 = installer 0.4.x, no SONG_*/CAT_*; 2 = installer 0.3.x, no MOD_*; 1 = before 0.3.0, no STATUS), u32 capacity_blocks (0 = no usable card), u32 lib_start (block), u8 slots (64), u8 mod_slots (15; 0 before proto 3), u16 max_data (4096), char version[16] (ASCII, NUL-padded; see below) = 32 B |
| 0x02 | LIST | — | 64 × (u8 valid, 256 B slot header as stored) = 16448 B. valid = the launcher's header check (`lk_header_ok`) |
| 0x03 | WRITE | slot, u32 offset, data (1..4096 B) | — |
| 0x04 | COMMIT | slot, 512 B = the slot's block 0 (header + image bytes 0..255, 0xFF-padded) | — |
| 0x05 | ERASE | slot | — |
| 0x06 | BOOT | slot | — |
| 0x07 | EXIT | — | — |
| 0x08 | STATUS | — | u32 boot_reason, u32 image_slot, u32 selected_slot, u32 swap_count, u8 lstate_valid, u8 handoff_valid, u8 0, u8 0 = 20 B |
| 0x09 | MOD_LIST | — | 15 × (u8 valid, 96 B mod slot header as stored) = 1455 B. valid = the engine's header check (§9) |
| 0x0A | MOD_WRITE | mod slot, u32 offset, data (1..4096 B) | — |
| 0x0B | MOD_COMMIT | mod slot, 512 B = the mod slot's block 0 (96 B header + body bytes 0..415, 0xFF-padded) | — |
| 0x0C | MOD_ERASE | mod slot | — |
| 0x0D | SONG_INFO | — | u32 cat_start (8192), u32 data_start (16384), u32 data_end, u32 seq, u16 count, u8 active copy (0, 1; 0xFF = none), u8 0, u32 max_data (16384) = 24 B |
| 0x0E | SONG_WRITE | u32 block, data (n × 512 B, n = 1..32) | — |
| 0x0F | SONG_CRC | u32 block, u32 count (1..4096) | u32 crc32 (zlib) of the blocks as read back |
| 0x10 | CAT_WRITE | u8 copy, 3 pad, u32 block offset (1..32), data (n × 512 B, offset + n ≤ 33) | — |
| 0x11 | CAT_COMMIT | u8 copy, 3 pad, 512 B = the copy's header block (§12.1) | — |
| 0x12 | REGION_READ | u32 block, u16 count (1..32) | count × 512 B |
| 0x13 | STORE_READ | u32 block offset (0..63), u16 count (1..32), offset + count ≤ 64 | count × 512 B |
| 0x14 | STORE_WRITE | u32 block offset (0..63), data (n × 512 B, n = 1..32), offset + n ≤ 64 | — |
| 0x15 | STATS | u8 flags (bit 0 clear, bit 1 CPU, bit 2 CPU + phases), 3 pad | 14 × u32 = 56 B, 17 × u32 = 68 B with bit 1, 21 × u32 = 84 B with bit 2; see below |
| 0x16 | JAM_COMMIT | u8 index copy (0, 1), 3 pad, 512 B = the new jam pool header (§12.5) | — |

- **INFO** `version`: the installer's version string (`INST_VERSION`, today `"0.10.0"`), copied
  into a zeroed 16-byte field, so it is NUL-padded. A host strips trailing NULs and must also
  accept 16 characters with no NUL.
- **WRITE**: `offset` = byte offset in the slot; multiple of 512, ≥ 512 (block 0 is COMMIT's),
  and the whole 512-rounded write inside the slot. A short last block is padded with 0xFF.
  The device remembers **one** "open" slot (`open_slot`, RAM; none at start) whose header it
  has already invalidated. A WRITE to any other slot first invalidates that slot's header
  (block 0 ← zeros, read back; the WRITE fails with status 5 unless the header no longer
  passes) and makes it the open slot. The open state is global, not per slot, and it is
  cleared (no slot open) by:
  - an ERASE of **any** slot (card present, well-formed request, slot 0..63), before the erase runs, whatever
    its result;
  - a COMMIT of **any** slot that got past the header and sha256 checks, whatever the write's
    result. A COMMIT refused with status 3, 6, 7 or 8, or failing with 5 while reading the body
    back, leaves the open slot unchanged.

  So after COMMIT or ERASE of slot A, the next WRITE to slot B (or A) invalidates again; a
  WRITE to B in between also closes A. INFO, LIST, STATUS, BOOT and EXIT don't change it.
- **COMMIT**: the header must pass the launcher's check (§3: magic, abi, size, crc32, flags and
  reserved 0, load_addr 0x30000, 8 < size ≤ 0xCD000). The device reads the body back from the
  eMMC, hashes image bytes 0..size-1 (the first 256 from the COMMIT payload) and compares the
  header sha256, and checks the §3a app tag over the same bytes (status 10 if it fails, the
  launcher's install rule); only then it writes block 0 and reads it back. **The header is written last**,
  so a half-written slot is never valid. A COMMIT that fails after the hash check may still
  have left its (correct) header on the card; the next WRITE invalidates it again.
- **ERASE**: block 0 ← zeros, read back; fails (status 5) unless the header no longer passes.
- **BOOT**: the slot must be valid. After the response: eMMC off, RAM block request BOOT_SLOT,
  GPREGRET2 = the slot's BOOT_SLOT code (§2a: 0x80 + slot, or 0xD0 + slot - 32 from slot 32), RESETREAS cleared, cold reboot; the launcher installs the slot.
- **EXIT**: after the response, `sprl_exit()` (GPREGRET2 = 0x5A, launcher menu).
- **STATUS** (proto 2, installer 0.3.0+): read only, no card needed (answers like INFO without
  one), no eMMC access, changes no state. `boot_reason` and `image_slot` are the §2b handoff
  block's launcher->app fields as the installer read them at its start (`boot_reason` = the
  RESETREAS bits the launcher saw, §2c; no bit = power-on); `handoff_valid` = 0 when the block
  was invalid (the RAM block is best effort), and then `boot_reason` = 0 and `image_slot` =
  0xFFFFFFFF. `selected_slot` and `swap_count` come from the §5 lstate at 0x2F000, read through
  the flash's memory map (the installer never writes internal flash); `lstate_valid` = 0 when it
  fails its check (magic, abi, size, crc), and then `selected_slot` = 0xFFFFFFFF and
  `swap_count` = 0. An installer before 0.3.0 answers status 2 (unknown command): a host shows
  that STATUS needs a newer installer and carries on.
- **Mod slots** (proto 3, installer 0.4.0+): the 15 slots of the §9 mod area, slot i at block
  `area + (i + 1) × 2048` (`area = lib_start - 16 MiB`). The same rules as the library slots,
  with the §9 header: **MOD_WRITE** like WRITE, but the whole 512-rounded write must stay in the
  slot's first 32,768 bytes (a `.sprlmod` is at most that); offset ≥ 512, multiple of 512.
  **MOD_COMMIT**: the header must pass the engine's check (§9: magic, api 1, header size 96,
  permission bits 0..3 only, reserved 0, manifest length < body length ≤ 32,672, name byte 31 =
  0, header crc32), else status 7. The device reads the body back from the eMMC (body bytes
  0..415 from the payload), compares its sha256 with the header's (status 8) and its crc32 with
  the header's (status 7), and only then writes block 0 and reads it back: header last.
  **MOD_ERASE** like ERASE. The open slot is the same single one as above: a MOD_WRITE to mod
  slot i closes any library slot and the reverse, and MOD_COMMIT/MOD_ERASE clear it as
  COMMIT/ERASE do. The device doesn't parse the manifest or the file table (`sprl_mod.py
  check` does, before a host sends anything). MOD_LIST, MOD_WRITE, MOD_COMMIT and MOD_ERASE need
  a card (status 6 without one). The engine's state and store blocks are never written (a new
  mod in a slot starts with an empty store: §9 binds a store to its mod's name). An installer
  before 0.4.0 answers status 2 to 0x09-0x0C: a host checks INFO `proto` ≥ 3 first and says
  that mods need a newer installer. Hosts for proto 1 and 2 work unchanged: no earlier command,
  payload or status changed (INFO byte 13 was 0 and is now 15).
- **Songs** (proto 4, installer 0.5.0+): the sp-1ll song region and its catalog (§12). All need
  a card (status 6). An installer before 0.5.0 answers status 2 to 0x0D-0x12: a host checks
  INFO `proto` ≥ 4 first. Earlier commands are unchanged. None of them touches the open slot.
  - **SONG_INFO**: the region's bounds on this card and the active catalog copy (the newer one
    whose header and entries pass, §12.1), with its seq and count (0, 0 and 0xFF without one).
  - **SONG_WRITE**: whole blocks inside `[16384, data_end)` (else status 4); written as sent,
    no read-back (SONG_CRC is the check). A song is never valid by its bytes alone: only a
    committed catalog entry points at it.
  - **SONG_CRC** and **REGION_READ**: read only, over `[8192, data_end)` (the catalog copies,
    the reserved blocks and the song data), else status 3. A host reads the catalog with
    REGION_READ and checks an upload with SONG_CRC.
  - **CAT_WRITE**: entry blocks (block offset ≥ 1) into the **inactive** copy only (status 4
    for the active one): copy 1 if copy 0 is active, else copy 0.
  - **CAT_COMMIT**: the inactive copy again (status 4), then status 7 unless the header passes
    (magic, version 1, count ≤ 256, data_start 16384, data_end = this card's, header crc32),
    its seq is the active seq + 1 (any seq when no copy is active), the entries on the card
    match its `entries_crc`, and every entry lies inside `[16384, data_end)` with len ≥ 1.
    Only then the header block is written and read back (status 5 if it differs). **The header
    is written last** and only into the copy nobody reads, so an interrupted upload or catalog
    update leaves the previous catalog in force.
  A song upload: SONG_INFO, read the active catalog (REGION_READ), pick free blocks (first fit,
  16-block aligned), SONG_WRITE the song, SONG_CRC it against the local crc32, then CAT_WRITE
  the new entry list and CAT_COMMIT the header with seq + 1 (`sprl_install.py song push`, the
  studio's sp-1ll page).
- **sp-1ll's store** (proto 5, installer 0.6.0+): sp-1ll's §11 app-store window **only**
  (`w = sprl_store_window(capacity, crc32 of "sp-1ll" NUL-padded to 32 bytes)`; SP-1: block
  7,569,600, window 2), where sp-1ll keeps its tuning record. Offsets are blocks from `w`;
  outside `[0, 64)` or a bad count or length is status 3. Both need a card (status 6). An
  installer before 0.6.0 answers status 2 to 0x13-0x14: a host checks INFO `proto` ≥ 5 first.
  Earlier commands are unchanged; neither touches the open slot. No other app's window is
  reachable.
  - **STORE_READ**: read only.
  - **STORE_WRITE**: written as sent, through the write guard (status 4 if it refuses), no
    read-back. The device does not parse the store format: the host writes like the app
    does (§11: the copy not holding the newest record, data first, header last, seq + 1;
    `tools/sprl_tune.py`, the studio's sp-1ll page). Deleting the record = zeroing both
    header blocks.
- **STATS** (proto 6, installer 0.7.0+): where the device's time went since boot or the last
  clear, for tuning transfers; read only, no card needed, no eMMC access. Flag bit 0 zeroes
  the counters after this read (installer 0.7.0 takes any non-zero byte as clear: send bit 1
  only to proto ≥ 7). Times in µs (u32, they wrap), counted per request frame
  (an empty frame is not one): `frames`, `rx_bytes` (frame bytes with the 0x00), `rx_us`
  (first byte → 0x00), `rx_wait_us` (of rx: asleep with nothing to read, i.e. waiting for the
  host or the wire), `handle_us` (0x00 → response ready: decode, crc32, command), `write_us`
  (of handle: in the eMMC driver's write), `card_us` (of write: waiting for the card to finish
  programming, DAT0 busy and CMD13 polls), `write_blocks`, `tx_us` (response out), `gap_us`
  (response sent → next frame's first byte, host turnaround; gaps of 1 s or more are not
  counted), then the driver's retry counters `crc_errors`, `timeouts`, `burst_aborts`,
  `fallbacks`; with bit 1 (proto 7) three more: `cpu_main_us` (the installer's main thread),
  `cpu_other_us` (every other thread: USB stack, workqueues, input; an ISR counts to the
  thread it interrupted), `cpu_idle_us`; with bit 2 (proto 8; an 0.8.x ignores it) those three
  and four more: `decode_us` (of handle: COBS decode), `crc_us` (of handle: the request crc32
  check), `handle_main_us` (of handle: CPU on the main thread; the rest went to other threads
  and ISRs, or to sleeps in the eMMC driver), `rx_reads` (CDC ACM reads that returned bytes,
  about one per USB OUT transfer: `rx_bytes / rx_reads` near 1024 = 1 KiB transfers, near 64 =
  one per packet). With a request window, `rx_us` runs from the first byte
  the main loop takes of a request (often already buffered) to its 0x00. An installer before 0.7.0 answers status 2: a host says STATS needs a newer
  installer. Earlier commands are unchanged; STATS touches no state but its counters
  (`sprl_install.py stats`, `sprl.js` `stats`).
- **JAM_COMMIT** (proto 9, installer 0.10.0+): a jam sent back into sp-1ll's jam pool (§12.5).
  The pool = the active
  catalog's first entry with the jam flag that lies inside the song data and is longer than
  130 blocks (the one sp-1ll takes). The host first SONG_WRITEs the jam at the pool's free tail
  (pool block = the old write pointer `wp`) and the whole new index (the old entries + the new
  one) into the **inactive** index copy (pool blocks 2 + 32 × (1 − act)), then sends the new
  header. The device writes nothing until every check passes:
  - status 3: index copy > 1, or a payload that is not 4 + 512 B;
  - status 4: no pool, no valid header copy in the pool (magic, crc32, wp ≥ 66, count ≤ 256,
    act < 2; the newer valid one by seq is the old header), the index copy byte is not
    1 − old act, the old wp is not inside the pool, the new wp is not in `(old wp + 2, pool len]`,
    or the new index entry's start is not the old wp (a jam written elsewhere);
  - status 7: the new header is not valid as above, or not the successor (seq, count and next
    each the old + 1, act = the index copy byte); the new index (count × 64 B) does not match
    the header's index crc32; its first old-count entries are not byte-identical to the old
    active copy's; the new entry's id is not the old next or its len is not new wp − old wp;
    the jam's block 0 lacks the magic, its crc32 or id = the old next; an event block (from jam
    block 2, the master-record audio blocks its head names skipped) has a head with id ≠ the
    jam id's low 16 bits, seq ≠ its index, used > 504 or a CRC-16/CCITT-FALSE that does not
    match bytes 8..511; or the walk does not end exactly at the jam's len.
  Then the header is written into pool block seq & 1 (the older copy) and read back (status 5
  if it differs). Needs a card (status 6); touches no open slot. An installer before 0.10.0
  answers status 2: a host checks INFO `proto` ≥ 9 first (`sprl.js` `jamCommit`,
  `sprl_install.py` `jam_commit`).

- **Request window** (proto 7, installer 0.8.0+): the device buffers incoming bytes (24 KiB)
  while it runs a request, so a host may send the next request before the answer to the
  previous one: at most **two** requests in flight, and only WRITE, MOD_WRITE, SONG_WRITE and
  CAT_WRITE. Every other command (COMMIT, MOD_COMMIT, CAT_COMMIT, SONG_CRC, ...) is sent only
  once every earlier answer has been read and was status 0, so a commit never follows a
  failed write. Answers come in request order; each request's timeout starts once the answer
  before it has arrived. After a failed write the host stops: the request still in flight may
  run (its answer is discarded by seq), which the torn-write rules already cover (the slot's
  header stays invalid until COMMIT; a song is unused until CAT_COMMIT). A host sends no second
  request to an installer before proto 7 (`sprl_install.py` and `sprl.js` `Link.send`, window
  set by `info()`).

**Status:** 0 OK, 1 bad packet (crc32/COBS/length/status byte ≠ 0), 2 unknown command, 3 bad
argument, 4 write guard refused, 5 eMMC I/O error, 6 no usable eMMC (init failed or ≤ 128 MiB),
7 bad header (MOD_COMMIT: also a body crc32 that differs from the header's; JAM_COMMIT: the
header, index or jam fails its check), 8 sha256
mismatch, 9 slot is empty, 10 no valid app tag (COMMIT: the body has
no valid §3a app tag for exactly `image_size`, the launcher's install rule; header not written).

**Write guard** (`inst_write_ok`, every eMMC write goes through it): a write must lie wholly
inside **one** of these windows: the library `[lib_start, lib_start + 64 MiB)` (the 64
slots, up to the card capacity), the mod slots `[area + 2048, lib_start)` (the 15 mod slots),
the song data `[16384, area - 8192)`, the used blocks of one catalog copy, `[8192, 8225)` or
`[8256, 8289)` (§12), or sp-1ll's 64-block app-store window (§11). So never `[0, 8192)`,
never the reserved catalog blocks, never the guard `[area - 8192, area)`, never the engine's
state and store blocks `[area, area + 16)` (nor the rest of area MiB 0, which holds the other
30 app-store windows, §11), never past the card, never across two windows; card > 128 MiB.
Behind it, the driver refuses any write outside the three windows the installer sets once at
init (`sprl_emmc_set_write_windows`): `[area + 2048, capacity)` (the adjacent library and mod
slots), `[8192, area - 8192)` (catalog, reserved and song data) and sp-1ll's store window.
`apps/installer/tests` checks every block of the card and past it against an independent
model, for the guard and for the driver windows, and that the driver allows nothing the guard
refuses outside those three windows.

**eMMC writes** (`sdk/lib/sprl/emmc.c`, `CONFIG_SPRL_EMMC_WRITE`, default n): CMD24
single block, CRC16 sent, CRC status token checked ("010"), busy + CMD13 until TRAN. After a
failed try, CMD13 until the card has left RCV/PRG, and a retry (3 tries) only from TRAN.
With `CONFIG_SPRL_EMMC_SPIM` (the installer sets it): data blocks move over SPIM3 at 16 MHz,
multi-block requests as CMD23 + CMD18 reads and CMD25 + CMD12 writes; a failed burst goes on
block by block, and the last try of every block is bit-banged. Every block stays CRC-checked.

**Device time bounds** (worst case, wall clock; host timeouts = bound + margin,
`sprl_install.py timeout_for`, margin 5 s):

| | Bound |
|---|---|
| one block written (`SPRL_EMMC_WRITE_BLOCK_MAX_MS`, all tries + recovery) | 1.5 s |
| one block read (`SPRL_EMMC_READ_BLOCK_MAX_MS`, 3 tries) | 0.8 s |
| WRITE, MOD_WRITE (invalidate + read-back + ≤ 8 blocks) | 9 × 1.5 + 0.8 = 14.3 s |
| ERASE, MOD_ERASE | 1.5 + 0.8 = 2.3 s |
| COMMIT (body read-back + header write + read-back) | ⌈size/512⌉ × 0.8 + 2.3 s |
| MOD_COMMIT (size = the whole `.sprlmod`, ≤ 32,768) | ⌈size/512⌉ × 0.8 + 2.3 s (≤ 53.5 s) |
| LIST | 64 × 0.8 = 51.2 s |
| MOD_LIST | 15 × 0.8 = 12 s |
| SONG_INFO (both catalog copies read) | 2 × 33 × 0.8 = 52.8 s |
| SONG_WRITE (a failed burst, then block by block) | 2 × n × 1.5 s (≤ 96 s) |
| CAT_WRITE | 52.8 + n × 1.5 s |
| CAT_COMMIT (copies, entries, header write + read-back) | 52.8 + 32 × 0.8 + 2.3 = 80.7 s |
| SONG_CRC | count × 0.8 s |
| REGION_READ | 32 × 0.8 = 25.6 s |
| STORE_READ | 32 × 0.8 = 25.6 s |
| STORE_WRITE (a failed burst, then block by block) | 2 × n × 1.5 s (≤ 96 s) |
| JAM_COMMIT (catalog, pool headers, both index copies, the jam's n blocks, header write + read-back) | 52.8 + (33 + 2 + 64 + n) × 0.8 + 2.3 s |
| INFO, STATUS, STATS, BOOT, EXIT | ≤ 0.8 s |

A healthy card is far faster; the bounds are for a card that times out every try. The
installer's main thread feeds the WDT (~5 s): a host that stops reading mid-response ends in
a WDT reset (launcher menu), not a hung device.

How often a host reads is informative, not normative: both hosts wait at most 0.2 s per read
(`sprl_install.py` serial timeout, and its simulator's `select`; `sprl.js` `POLL_MS`). Any interval works as
long as the host keeps reading while a response is pending (a gap near the ~5 s WDT can reset
the device mid-response) and honors the per-command timeouts above.

## 7. Sim bridge (native_sim, snippet `sp1-sim`)

Build any SDK app with `-b native_sim/native/64 -S sp1-sim`. The snippet gives the sp1
devicetree labels on Zephyr emulators (gpio-emul, adc-emul) plus the `sprl,pwm-sim` LED model,
and adds the node `sprl,sim-bridge`, which sets `CONFIG_SPRL_SIM`. Code:
`sdk/lib/sprl/sim/` (host side in `sprl_sim_bottom.c`). Proto version 1.

**Options** (of `zephyr.exe`, next to native_sim's own `--no-rt`, `--stop_at=<s>`, `-testargs`):

| Option | Default | Meaning |
|---|---|---|
| `--sprl-dir=<path>` | `$SPRL_SIM_DIR`, else `./sprl-sim` | sim dir, created if missing |
| `--sprl-resetreas=<hex>` | `0x4` (SREQ) | what `sprl_reset_reason()` returns |
| `--sprl-wdt=on\|off` | `on` | the TE bootloader's watchdog runs: 5000 ms without a feed = exit 12 |
| `--sprl-stop-feed-at=<ms>` | none | test hook: feeds after that sim time are ignored, so exit 12 comes 5000 ms after the firmware's last feed up to then |
| `--sprl-wait` | off | boot only once a client has connected and sent its first line |
| `--sprl-audio=wav` | off | the app's `sprl_sim_audio()` frames go to `<sim dir>/audio.wav` (48 kHz, 16-bit stereo; the header is updated on every write) |

Numbers must be non-empty, whole, non-negative and in range (`--sprl-resetreas` ≤ 0xFFFFFFFF);
a bad value exits non-zero with a message before the sim dir is touched. The socket path
length is checked before anything is created.
Tests and CI run with `--no-rt` (the default is real-time pacing) and time everything by `t`.

**Sim dir files:**
- `handoff.bin`, 257 B: bytes 0-255 = the §2b RAM block (struct at offset 0), byte 256 =
  GPREGRET2. Read at start; written at exit only if it was read (a refused start leaves it
  alone). GPREGRET2 carries over every exit but 12, which writes it as 0x00 (hardware loses it
  on a WDT reset, §2a). The RAM block carries over only
  the soft resets, exit 10 (`sprl_exit()`) and 13 (fault reboot); exits 0, 11 and 12 write
  bytes 0-255 as zeros (power-off loses RAM; after a WDT reset it is not counted on, §2b).
- `emmc.img`: sparse, 7,733,248 × 512 B (§4 SEC_COUNT, so lib_start = 7,602,176), resized to
  that if it differs. `sprl/emmc.h` works on it; the write window is enforced as in `emmc.c`:
  no window = every write refused, outside it = `-EPERM`, nothing written.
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
buffer is full is disconnected (warning on stderr) and the sim runs on. With `--sprl-wait` (a
scripted run) it first waits up to 10 s of host time for the reader, sim time standing still,
so a short stall of the client loses no line.

Inputs (client to sim). Any input may carry `"at":<sim ms>`: it is applied at the first bridge
poll (once per kernel tick, 10 ms) with uptime ≥ `at`. Each poll first applies the waiting
lines now due, then reads new lines; so due lines go in arrival order. No `at`, or `at`
passed: applied when read. At most 32 lines wait, each under 120 B. A line over 511 B gets
one `long` error and is discarded up to its `\n`.

| Line | Effect |
|---|---|
| `{"key":K,"down":true\|false}` | K = `track_1`..`track_4`, `play`, `rwd`, `fwd`, `vol_down`, `vol_up`, `fn` |
| `{"fader":1..4,"v":0..1}` | raw `round(v*4080)` on ADC ch 3, 6, 2, 7 (`zephyr,user` fader1..4) |
| `{"batt_mv":mV}` | ch 4 at that pin voltage, 0..3300 (the divider is not modeled) |
| `{}` | no-op (e.g. the first line after `--sprl-wait`) |

Ladder keys: ch 0 (`adc_keys_track`: tracks + play) and ch 1 (`adc_keys_transport`). For the
keys held on a channel the bridge takes the threshold listed in the `press-thresholds-mv` of
exactly those keys (first match in key order, then list order); all up = 0 mV. T1+T4 = 1156 mV.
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

Debug builds (`CONFIG_SPRL_DEBUG`) on an arch with coredump support (sp1; not the
sim) run Zephyr's coredump on a fatal error (`MEMORY_DUMP_MIN`: registers, the faulting
thread's struct and stack) through the SDK backend (`DEBUG_COREDUMP_BACKEND_OTHER`,
`sdk/lib/sprl/debug/dump.c`). It writes a RAM buffer, then calls the weak hook
`sprl_dump_store(dump, len)` in fatal context, before the safety kit's reboot (§2a FAULT).
**Storage on sp1: none yet.** The SDK hook only logs the size and tag; the dump storage
(a flash partition at the top of the app slot) waits until self-write is verified on hardware. The
logging-over-CDC backend is not used: it loses the bytes in fault context.

**Dump = header + payload.** Integers little-endian (`struct sprl_dump_hdr`,
`sdk/include/sprl/debug.h`):

| Off | Size | Field |
|---|---|---|
| 0 | 8 | magic `"SPRLDUMP"` |
| 8 | 2 | version (=1) |
| 10 | 2 | flags: bit 0 = truncated (the payload was cut at `CONFIG_SPRL_DEBUG_DUMP_SIZE`, default 4096); other bits 0 |
| 12 | 4 | len: payload bytes after the header |
| 16 | 4 | tag_crc32: §3a app tag crc32 of the image that crashed |
| 20 | 4 | tag_size: §3a app tag image_size |
| 24 | 4 | crc32 (IEEE, = `zlib.crc32`) over header bytes [0, 24), then the payload |

The payload is Zephyr's coredump stream unchanged: the bytes the logging backend prints
between `#CD:BEGIN#` and `#CD:END#` (header `ZE` v2, arch block, memory blocks;
`zephyr/scripts/coredump/coredump_parser/log_parser.py`), so `coredump_gdbserver.py` takes it
as is. A reader refuses a dump whose magic, version, length (file size = 28 + len) or CRC is
wrong, and only warns on the truncated flag.

**Text form** (a log or a UART, for any future transport): one line containing
`#SPRL-HDR:<56 hex digits of the header>`, then Zephyr's `#CD:BEGIN#`, `#CD:<hex>` lines,
`#CD:END#` (any prefix before `#`; `#CD:ERROR CANNOT DUMP#` = no dump). Zephyr's
`coredump_serial_log_parser.py` reads the same lines and ignores the header line.

**ELF match:** the dump is tied to an ELF only by the tag: `tools/sprl_debug.py dump` picks the
`zephyr.elf` whose sibling `zephyr.bin` seals (§3a) to the same crc32 and size. No match:
exit 4, never a guess. Unsealed images (native_sim, tag 0/0) match nothing.

**Debug-kit USB identity:** `SPRL_DEBUG` sets the CDC ACM console to 1209:726C (pid.codes,
requested in pidcodes#1462; `tools/udev/60-sprl.rules`). `sprl_debug.py` auto-detects only that ID and sends
shell lines only to it (or to `--port`): each starts with Ctrl-U (0x15, clears a half-typed
line without running it) and ends with CR. It never writes to the installer, spike, midi (apps/midi or sp1-midi) or
the TE bootloader. After a fault the device reboots into the launcher, which has no USB: the
log stops until the app runs again.

## 9. Mod file (`.sprlmod`)

**Not yet run on hardware:** the engine and mods are checked on `native_sim` and in the
emulator (`emu/`, no eMMC model there); the device paths below (eMMC mod area, installer
MOD_* commands) are host-tested but have not run on a real SP-1.

A mod is content for `apps/engine`: Lua 5.4 text plus data files. Mods are **trusted
content**: the engine bounds CPU per tick, memory and the library surface, but the VM runs in
the same address space as the safety kit (no MPU/userspace isolation yet, a device item), so a
mod is not "safe by construction". Packer/checker: `tools/sprl_mod.py` (`pack`, `check`,
`sim-put`; `main(argv) -> int`).

**File** = 96-byte header + body; body = manifest + file table. Little-endian. At most
32,768 bytes in all.

| Off | Size | Field |
|---|---|---|
| 0 | 8 | magic `"SPRLMOD1"` |
| 8 | 2 | api (=1) |
| 10 | 2 | header size (=96) |
| 12 | 2 | permissions: bit0 `led`, bit1 `input`, bit2 `fader`, bit3 `store`; other bits 0 |
| 14 | 1 | icon: 8-LED bitmask, bit0..3 = Track1..4, bit4..7 = Play1..4 top to bottom (as §3) |
| 15 | 1 | reserved, 0 |
| 16 | 4 | manifest length M (`M < body length`) |
| 20 | 4 | body length B |
| 24 | 32 | sha256 of the body |
| 56 | 32 | name, UTF-8, NUL-padded, byte 31 = 0 |
| 88 | 4 | crc32 of the body |
| 92 | 4 | crc32 of bytes [0, 92) |

- Header name, icon, permissions and api mirror the manifest; `check` refuses a mismatch. The
  engine reads only the header (no JSON parser on the device) and checks magic, api, sizes,
  permission bits, reserved byte, name termination, both crc32s. The sha256 is for host tools
  and the catalog; the engine has no hash code yet.
- **Manifest** (body bytes [0, M)): a JSON object with exactly `name` (1-31 UTF-8 bytes),
  `version` (1-15), `author` (1-63), `api` (=1), `icon` (0-255), `permissions` (unique, from
  `led`, `input`, `fader`, `store`). The packer writes it with sorted keys, no spaces.
- **File table** (body bytes [M, B)): entries until the end, each `u16 name length (1-32)`,
  `u16 0`, `u32 size`, name, data. Names `[A-Za-z0-9._-]`, not starting with `.`, unique.
  `main.lua` is required and must be text (not starting with `\x1b`); the other files are
  data, visible to the mod as `files[name]` (strings). A mod directory for `pack` is
  `manifest.json` + `main.lua` + data files, flat.

**Storage**: on the eMMC (the device's card, or the sim's `emmc.img`, §7), below the image
library (§4): `area = lib_start - 16 MiB` (block 7,569,408 with the SP-1 capacity).

| Block | Content |
|---|---|
| `area` | engine state: magic `"SPRLENG1"`, u8 running slot, u8 faulted slot (0xFF = none), 2 pad, u32 running header crc32, u32 faulted header crc32, u32 crc32 of the 20 bytes before |
| `area + 1 + i`, i = 0..14 | store of slot i: magic `"SPRLKV1\0"`, u32 crc32 of the entries, u32 owner = crc32 of the owning mod's 32-byte header name field, 15 × 32-byte entries (key[12] NUL-padded, u8 type 0 empty / 1 int32 / 2 string, u8 length, value[18]) |
| `area + 16` .. `area + 63` | unused, nobody writes them |
| `area + 64` .. `area + 2047` | app store: 31 windows of 64 blocks (§11) |
| `area + (i + 1) × 2048`, i = 0..14 | slot i: one `.sprlmod` file from its first byte (1 MiB per slot; only the first 32 KiB are ever written) |

The engine's eMMC write window is `[area, area + 16)`: state and store blocks only. Slots are
written by the installer on the device (MOD_LIST/MOD_WRITE/MOD_COMMIT/MOD_ERASE, §6; host:
`sprl_install.py mod ls|push|rm`, the studio) and by `sprl_mod.py sim-put` on the sim; neither
writes the state or store blocks. A store whose owner differs from the running mod's name
reads as empty (a store written before the owner field, owner 0, too), so a different mod put
into a slot starts with an empty store while a new version of the same mod keeps its own. The
`.sprl` library (§4) is unchanged. The engine reads the mod area again only at its start: a
mod pushed while the engine runs shows up the next time the engine is started.

**Engine rules:**
- Autostart: the lowest valid slot, unless the state names it (same header crc32) as faulted.
  Before a mod starts the engine records it as running; an exit gesture or power-off (kit
  hooks) clears that. A running mark found at boot (WDT reset, fault reboot, power loss, a sim
  killed or stopped by `--stop_at`) becomes the faulted mark. A Lua error or budget overrun
  marks it faulted at once. No usable eMMC: no mods, an empty menu.
- Menu: Track k LED at 1/4 = a mod in slot k-1; Play 4 (bottom Play LED) at 1/4 = a mod faulted. Press and
  release Track k alone to start slot k-1 (this clears its faulted mark). A mod error returns
  here with a log line `mod '<name>' (slot <n>) stopped: <reason>`; never a reboot.
- Budget per 10 ms tick: 5,000 units. A VM instruction costs 1; a pattern-match step
  1 + (remaining subject x remaining pattern) / 64; each `find`/`match`/`gmatch`/`gsub` call
  subject x pattern / 64; `load` source bytes / 16. On the device also a 50 ms wall-clock
  deadline per tick (native_sim time stands still while code runs, so only the units apply
  there). Heap 64 KiB (the file buffer is separate, so a full 32,768-byte mod loads);
  `string.rep`/`table.concat` results 8,192 B; `table.concat`/`table.move` 4,096 elements;
  pattern subject 4,096 B, pattern 256 B; 16 timers. TODO (needs a device): calibrate the
  5,000 units and the 50 ms deadline against measured nRF52840 time per tick; both are
  estimates, not measured on hardware.
- Store writes: at most one store block a second (plus one on a clean end). On the device a
  write blocks the engine loop for the write's duration (healthy card: milliseconds; a
  failing one up to 1.5 s); the exit/power-off hooks write at most two blocks.
- 24 nested C calls (`LUAI_MAXCCALLS`). The parser counts against the same limit, so source
  nesting (parentheses, blocks, functions, table constructors) is limited to about 20 levels
  in a main chunk, fewer inside callbacks or nested `load`; past it the error is
  `C stack overflow`.
- An overrun is not catchable: `pcall`/`xpcall` rethrow it and `xpcall`'s handler is skipped.
  `setmetatable` refuses a metatable with a `__gc` key (finalizers would run outside the
  budget). Loops inside C library code that run no VM
  instruction (e.g. `table.insert` on a table whose `__len` claims 2^31) end in a WDT reset
  on the device (the engine feeds only from its loop; `CONFIG_SPRL_WDT_APP_FEED`); on
  `native_sim` such a loop stops sim time instead (§7 limits).

**Mod API (api 1).** Globals: `assert error getmetatable ipairs next pairs rawequal rawlen
rawget rawset select setmetatable tonumber tostring type _G _VERSION string table math utf8`
(`string.dump` removed; `setmetatable` without `__gc`); `pcall`/`xpcall` (overruns rethrown); `load(text [, name [, mode
[, env]]])` (strings only, text only, `mode` ignored); `collectgarbage("count")` only;
`log(...)`; `files`; `timer`; and per permission `led`, `input`, `fader`, `store`. No `io`,
`os`, `debug`, `package`, `require`, `dofile`, `loadfile`, `print`, `warn`, `coroutine`.
Numbers are 32-bit (`LUA_32BITS`: int32 integers, float).

| Call | Effect |
|---|---|
| `led.set(i, duty)` | LED i = 1..8 (Track1..4 left to right, Play1..4 top to bottom), duty 0..1 (clamped) |
| `led.fade(i, duty, ms)` | linear fade to duty over ms (0..60000), in 10 ms steps |
| `input.on(key, fn \| nil)` | key = `track_1`..`track_4`, `play`, `fn`; `fn(down)` on press/release |
| `timer.every(ms, fn)` / `timer.after(ms, fn)` | ms 1..86,400,000; returns an id; fires on the first tick at or after the due time |
| `timer.cancel(id)` | an id stays unique: a stale id never cancels a later timer |
| `fader.get(i)` | fader i = 1..4 as 0..1 |
| `store.get(key)` / `store.put(key, v)` | key 1-11 bytes; v integer, string ≤ 18 B, or nil (delete); 15 keys; written at most once a second; empty for a mod new to its slot |
| `log(...)` | one log line `mod: ...` (≤ 120 chars) |

The safety kit's gestures stay active under every mod while the kit's input and work threads
run: Track1+Track4 hold = back to the launcher (any other key pressed while its LEDs are lit
cancels it), 3 s Function = power off. Neither has been seen working on hardware under the
engine.

## 10. Catalog (`catalog.json`)

A list of mods for the library page (`tools/web/catalog/`). **Mods only**: a
native `.sprl` image is full-privilege code, and a hash proves integrity, not intent, so native
apps are "build from source" until signing exists. There is no install button yet (§9,
storage); the page shows each sha256 so a download can be checked by hand. Checker:
`tools/sprl_catalog.py` (`check [--root DIR]`, `entry`; `main(argv) -> int`).

UTF-8 JSON: `{"catalog": 1, "mods": [entry, ...]}`, exactly those two keys, at most 256
entries. Each entry has exactly these keys:

| Key | Value |
|---|---|
| `name` | as the manifest (§9): 1-31 UTF-8 bytes |
| `version` | as the manifest: 1-15 bytes; `name` + `version` unique in the catalog |
| `kind` | `"mod"`; anything else is refused |
| `api` | mod API level, as the manifest (=1) |
| `icon` | 0-255, the 8-LED bitmask of the manifest (§9) |
| `size` | bytes of the `.sprlmod`, 97-32,768 |
| `sha256` | 64 lowercase hex digits: sha256 of the **whole** `.sprlmod` file (what `sha256sum` prints; not the header's body hash) |
| `license` | SPDX identifier or a flat `AND`/`OR`/`WITH` expression, at most 64 chars |
| `source` | where the mod comes from: an `https://` URL, or a path inside the sp-1ral repository (`[A-Za-z0-9._-]` segments joined by `/`, none starting with `.`), at most 200 chars |

`check --root DIR` packs every relative `source` directory with `sprl_mod.py` (the packer is
deterministic) and requires the entry's `size`, `sha256`, `name`, `version`, `icon` and `api`
to match. `.gitattributes` keeps `mods/**` at LF line endings in every checkout, so the packed
bytes and sha256 of a repo source do not depend on `core.autocrlf`. `https` sources are never
fetched by the tools. The page renders text only (no HTML
from the catalog), links only `https` sources and hides entries whose `kind` is not `"mod"`.

## 11. App store (`sprl/store.h`, `CONFIG_SPRL_STORE`)

One small record per `.sprl` app on the eMMC, in blocks of the §9 mod area's first MiB that
nothing else uses. It is an extension: no earlier block, command or field changes.

| Item | Value |
|---|---|
| region | `[area + 64, area + 2048)`, `area = lib_start - 16 MiB` (§9); SP-1: blocks 7,569,472 .. 7,571,455 |
| windows | 31 × 64 blocks (32 KiB); window `w` at `area + 64 + w × 64` |
| owner | crc32 of the app's name NUL-padded to 32 bytes (the §3 header's name field, as the app passes it) |
| an app's window | `w = owner mod 31` |
| copy `c` (0, 1) | blocks `[window + 32c, window + 32c + 32)`: block 0 = header, blocks 1..31 = data |
| header (28 B, the rest of its block zeros) | magic `"SPRLAPP1"`, u32 owner, u32 seq, u32 data length (≤ 15,872), u32 crc32 of the data, u32 crc32 of the 24 bytes before |
| card | > 128 MiB (as §6), else no store |

- **Read**: a copy counts only if its magic, owner, length and header crc pass and its data
  matches the data crc; of two, the higher seq (32-bit wrapping difference) wins. None: the
  record is empty (blank card, corrupt data, another app's record).
- **Write**: into the copy that does not hold the newest record, data first, **header last**,
  seq + 1. A write cut short (power loss, the caller's deadline) leaves the previous record.
- **Bounds**: `sprl_store_init()` sets the driver's write window (§6, `sprl_emmc_set_write_window`)
  to the app's 64 blocks, once; the store also refuses any block outside them itself. So an app
  using the store writes nothing else on the eMMC. `sdk/lib/sprl/tests` checks every write
  against an independent model of the window, at its edges and with the largest record, and the
  window against the engine blocks, the mod slots and the library for every owner.
- **Sharing**: apps whose owners land in the same window share it: each reads the other's
  record as empty, and a save replaces it.
- **Nobody else writes it**: the installer's guard and driver windows (§6) refuse every block of
  it except sp-1ll's window, which STORE_READ / STORE_WRITE (§6, proto 5) reach for sp-1ll's
  tuning record; the engine's window is `[area, area + 16)` (§9). No host command reads or
  writes any other window. The format is the same either way: the host writes like the app
  (the other copy, data first, header last, seq + 1).
- **Sim** (§7): on `emmc.img` like any eMMC access.
- **Time**: a save takes one block write per 512 data bytes + 1 (`SPRL_EMMC_WRITE_BLOCK_MAX_MS`
  each at worst, §6); `sprl_store_save()` starts no block after the caller's deadline.

### 11.1 sp-1ll's record (the tuning record)

sp-1ll's store data is its tuning record, then its device draws (written by the app itself).
The record, little-endian: u16 version (1), u16 count, count × u16 fields, u32 crc32 (zlib)
of everything before it; 4 + 2 × count + 4 bytes. The fields' order, defaults, ranges and
units are `apps/sp-1ll/engine/tune.h` (`SP1LL_TUNE_FIELDS`), mirrored by `tools/sprl_tune.py`
and the studio's `tools/web/sp-1ll/tune.mjs`. Fields only append: a shorter record takes the
defaults for the rest, a longer one's extra fields are ignored; a field outside its range is
clamped. Appended in sp-1ll 0.16.2 (count 82 → 86), 0.16.3 (86 → 89), 0.18.0 (89 → 90) and with
the tape bed's level (90 → 91; a record of 90 fields plays the default):

| Field | Name | Default | Range | Meaning |
|---|---|---|---|---|
| 82 | `cy_brake_tape` | 60 | 0-1333 | cycles a frame: the brake, tape |
| 83 | `cy_brake_crush` | 50 | 0-1333 | cycles a frame: the brake, crush |
| 84 | `cy_brake_wash` | 130 | 0-1333 | cycles a frame: the brake, wash |
| 85 | `brake_style` | 0 | 0-15 | the brake's sound: 0 tape, 1 crush, 2 wash; 3-15 kept for later styles (played as tape until then) |
| 86 | `cy_up` | 16 | 0-1333 | cycles a frame: the 24 to 48 kHz upsampler (a lo-fi mix at 24 kHz) |
| 87 | `cy_vdec` | 16 | 0-1333 | cycles a frame: a lo-fi voice's decode, the share of its cost a 24 kHz block does not halve |
| 88 | `lofi_24k` | 1 | 0-1 | 1: a lo-fi song (stored at 24 or 12 kHz) mixes at 24 kHz, upsampled to 48 kHz at the output; 0: always 48 kHz |
| 89 | `cy_midi` | 12 | 0-1333 | cycles a frame: a USB-MIDI clock (24 a beat, the stock USB driver's thread wake-ups) while it holds the tempo |
| 90 | `bed_lvl` | 717 | 0-5732 | the lo-fi tape bed's level on the master, linear: 0 off, 717 about -58 dBFS rms before the master volume, 5732 about -40 (twice the value = + 6 dB) |

A record written before 0.16.2 (82 fields) reads as `brake_style` 0, tape: the brake it had.

## 12. sp-1ll song region (`sprl/song.h`)

sp-1ll songs live on the eMMC below the §9 mod area, in what was the stock album area (the
first upload overwrites it for good). `tools/sprl_song.py` is the host mirror; `sprl_song.py
pack | check | sim-put | sim-ls`, `sprl_install.py song info | ls | push | rm`. All numbers in
512-byte blocks, `area` = the §9 mod area start (7,569,408 on the SP-1).

| Blocks | Content |
|---|---|
| [0, 8192) | never touched (old album start) |
| [8192, 8256) | catalog copy 0 (blocks 0..32 used) |
| [8256, 8320) | catalog copy 1 (blocks 0..32 used) |
| [8320, 16384) | reserved |
| [16384, area - 8192) | song data (`data_end` = 7,561,216 on the SP-1) |
| [area - 8192, area) | guard, never written |

A card of 128 MiB or less has no song region (`sprl_song_data_end()` = 0).

### 12.1 Catalog

Two copies; each is a 32-byte header in its block 0 (rest of the block 0) and up to 256
entries of 64 bytes from its block 1 on. Little-endian.

| Off | Header field |
|---|---|
| 0 | char magic[8] = `SP1LCAT1` |
| 8 | u32 seq (wrapping) |
| 12 | u16 count (≤ 256) |
| 14 | u16 version (1) |
| 16 | u32 data_start (16384) |
| 20 | u32 data_end (this card's) |
| 24 | u32 entries_crc = crc32 of the count × 64 entry bytes |
| 28 | u32 hdr_crc = crc32 of bytes [0, 28) |

| Off | Entry field |
|---|---|
| 0 | u32 start (absolute block) |
| 4 | u32 len (blocks, ≥ 1; [start, start + len) inside the song data) |
| 8 | u32 uid = the song header's crc32 (of bytes 0-507, stored at 508). Before sp-1ll 0.18.0 it was the crc32 of the whole block, 0x2144DF1C for every song (the CRC residue): a reader gives such an entry its header's crc32, and sp-1ll takes 0x2144DF1C in a set item, scene slot or jam start state as any song |
| 12 | u32 bpm, Q16.16 (0 = no grid) |
| 16 | u8 key: tonic 0-11 (C = 0), bit 7 = minor |
| 17 | u8 flags: 0x01 beat map, 0x02 slice, 0x04 hidden, 0x08 jam pool, 0x10 set record, 0x20 no grid, 0x40 pre-stretched |
| 18 | u16 duration (s) |
| 20 | char title[28] (UTF-8, NUL-padded) |
| 48 | char artist[16] |

A copy is **valid** when its header passes (magic, version, count, data_start, data_end =
this card's, hdr_crc) and its entries match entries_crc. The **active** copy is the valid one
with the newer seq (`(int32_t)(a - b) > 0`); none valid = no catalog. A writer puts the new
entries into the other copy first and its header (seq + 1) last, so a torn update leaves the
old catalog in force. Free space = the song data minus every entry's extent; hosts allocate
first fit at 16-block-aligned starts.

### 12.2 Song

A song is a header block followed by its stems, each a run of ADPCM blocks (stem i starts at
`stem[i].start` blocks from the song start, the first at 1; all stems padded to the longest).

| Off | Header field (512 B) |
|---|---|
| 0 | char magic[8] = `SP1LSNG1` |
| 8 | u16 version (1; 2 = stems at their own rates, byte 198, sp-1ll 0.19.0: older readers refuse it), u16 codec (0 = IMA-ADPCM 4-bit stereo) |
| 12 | u32 rate: 48000, or lo-fi 24000 / 12000 (the stems store every 2nd / 4th frame, the device holds each 2 / 4 frames; `frames`, positions, cues and the downbeat stay in 48 kHz frames, and a stem's blocks hold 505 stored frames) |
| 16 | u32 frames |
| 20 | u32 bpm, Q16.16 |
| 24 | u32 downbeat (frame of the first downbeat) |
| 28 | u8 beats per bar, u8 key (as 12.1), u8 key confidence (255 = set by hand), u8 tempo flags: 0x01 grid, 0x02 manual bpm (tempo match off), 0x04 bpm set by hand, 0x08 key set by hand, 0x10 pre-stretched; bits 5-7 (a pre-stretched song): the ratio of the set tempo it was counted at, 0 = 1:1 (and every song packed before), 1 = 2:1 (two of the song's beats to one of the set's), 2 = 1:2, 3 = 3:2, 4 = 2:3, 5 = 4:3, 6 = 3:4, 7 reads as 1:1. The studio writes and reads them (the song's own tempo is `orig_bpm` x the ratio); the device does not read them, `tools/sprl_song.py` writes 0 and shows them |
| 32 | u32 cue (bar), then 12 B hot cues (sp-1ll 0.20.0; were cue[1..3], unused): 7 × 13 bits little-endian, cue k (1-7) in bits 13(k-1)..13(k-1)+12 = its beat from the downbeat + 1, 0 = none (a song without a grid has none) |
| 48 | 4 × stem {u32 start, u32 len, u8 role (0 drums, 1 bass, 2 other, 3 vocals), i8 trim (0.25 dB), char name[6]} |
| 112 | u32 beat map start (blocks from the song start), u32 beat map count |
| 120 | chord sound {u8 type, u8 params[15], u32 slice start, u32 slice len, u8 root, i8 cents, u24 loop start, u24 loop end} |
| 152 | char title[28], char artist[16] |
| 196 | u8 roll order (2 bits per position: the role id; 0xE4 = drums, bass, other, vocals); u8 mono stems (sp-1ll 0.17.0: bit n = stem n stored mono, its blocks carry L = R and the device decodes the left only; bits 4-7 0; older firmware plays the same blocks as stereo); u8 stem rates (version 2 only, else 0: 2 bits per stem, stem n in bits 2n..2n+1: 0 / 1 / 2 = 48 / 24 / 12 kHz, 3 refused; `rate` at 12 is then the fastest stem's, and stem n's blocks hold 505 frames at its own rate); u8 baked speeds (sp-1ll 0.25.0; 0 = none, and every song packed before: bits 0-5 = the song speed's steps -3, -2, -1, 1, 2, 3 the song carries its stems and its wash for, bit 6 0, bit 7 = those tracks keep the pitch, else tape-style; the speed tracks below) |
| 200 | u8 chain[4][48] |
| 392 | u8 macro[4][25] |
| 492 | u32 notes start, u16 notes len, u8 notes bits, u8 bakes (the baked wash: bits 0-3 the levels, 0 = none; bits 4-7 the washed stems, bit 4 + n = stem n; a track a washed stem and level: the bake table below) |
| 500 | u32 orig_bpm, Q16.16 (pre-stretched songs: the tempo the song was counted at before the stretch, its own tempo divided by its ratio of the set tempo, so a song counted 2:1 has half its own here; `bpm` at 20 is then the tempo it was stretched to. The device reads `bpm` only) |
| 504 | u8 tape bed (0 none; not 0: brown noise on the master while this song leads and plays, at the tuning record's `bed_lvl` (§11.1; by default about -58 dBFS rms before the master volume), added after the effects, the grains and the echoes. The packers set 1 on a song with a lo-fi stem. Before sp-1ll 0.24.0: a level 1-255 under the "other" stem); u24 stem pans (sp-1ll 0.19.0; 0 = all centered, older firmware plays them centered): 6 bits per stem, stem n in bits 6n..6n+5, two's complement -31 (left) .. 31 (right), -32 reads as -31; a mono stem (byte 197) pans as a point (constant power, +3 dB at either end), a stereo one as a balance (the far side down to off, the near side at 1) |
| 508 | u32 crc32 of bytes [0, 508) |

A reader accepts a header when magic, version (1 or 2; version 2 with no stem rate of 3), codec, rate (one of the three) and crc pass and every stem with
len > 0 lies inside the entry's len (`sprl_song_hdr_ok`). Fields a host does not set are 0.

**Bake table** (a song whose header byte 499 has a level count N > 0: the song extent's last block).
The baked wash: a track ("bake") for every washed stem and level, N levels (1-8) of each of the
W washed stems (N × W tracks, 28 at most: 7 levels with 4 washed stems). A stem's bake at a level
is the stem's dry share and its wash in one track, (1 - a) × stem + wash(a × stem), a the stem's
amount, rendered before the upload: the player plays it in the stem's place, in the stem's slot
(its fader, its cut, its LED). The player's wash fader picks the level (bottom: the stems
themselves, level k around k / N of the travel); a move takes the washed stems to the level one
at a time, each an equal-power crossfade from the track it plays to the new one. A bake is a run
of ADPCM blocks like a stem, stereo, at the table's rate (24 kHz when every stem is lo-fi, else
48 kHz), padded to the song's length at that rate. The bakes are the same length and lie one
after the other, the last one ending at the table, a washed stem's levels 1 .. N and then the
next washed stem's (in stem order): the player finds them from the header alone (len = (the
table's block - the end of the stems and the note track) / (N × W); the track of washed stem w
(0 ..) at level k starts at the table's block - (N × W - (w × N + k - 1)) × len; a division with
a remainder, or a len shorter than the song: no bakes).

| Off | Field |
|---|---|
| 0 | char magic[8] = `SP1LBAK2` |
| 8 | u8 levels, u8 washed stems (both as in header byte 499) (bit n: stem n is washed: its bakes are played in its place), u8 rate shift (0 = 48 kHz, 1 = 24 kHz: the song's engine rate), u8 × 4 the stems' amounts (byte 11 + n: how much of stem n went into its wash, 1 .. 254 of 255, the rest of it is in its bakes dry; 0: all of it for a washed stem, none for another), u8 speed tracks (the entries after the wash's N × W; 0 = none) |
| 16 + 16 t, t < 28; then 512 b + 16 (t − 28 − 31 (b − 1)) in the table's block b ≥ 1 | track t, as below: 28 in the first block, 31 in each one more, each block's last 4 bytes the CRC-32 of its first 508 (bytes 496-507 of a further block 0) |
| 16 + 16 t | track t (0 ..): u32 start, u32 len (blocks from the song start, inside the extent, before the table), u8 flags (bit 0: stored mono, L = R), u8 stem, u8 level (1 ..; 0 = a speed track of the stem dry), i8 speed step (a speed track's: -3 .. 3, not 0; else 0), 4 × 0 |
| 508 | u32 crc32 of bytes [0, 508) |

**The speed tracks** (header byte 199): for each step named, every stem of the song and every
track of its wash again at that speed, to be played at x 1 where the player would resample (steps
-3 .. 3: x 0.5, 43691 / 65536, 0.75, 87381 / 65536, 1.5, 2; the ratio q in Q16). They lie one
after the other after the wash's tracks (no wash: after the note track, or the stems), the steps
up; at a step the stems in order, then the wash's tracks in the wash's order (a washed stem's
levels up, then the next stem's). A stem's track has the stem's rate and channels and
ceil(stored frames × 65536 / q) frames (stored frames: ceil(frames / 2^shift) at the stem's
rate); a wash track's has the wash's rate (24 kHz where every stem is lo-fi, else 48 kHz) and
ceil(W × 65536 / q) frames, W the song's frames at that rate; each takes the blocks its frames
need, so the player finds every one from the header alone. Frame j is the x 1 track at
j × q / 65536 through the player's 4-point Hermite (frames before the start: the first; after
the end: 0; a wash track: its first W frames), tape-style: pitch and tempo move together. A step
is baked whole, for every stem and every wash track, or not at all: the table lists the speed
tracks after the wash's in that order (level 0 a stem, else the wash's level; the step), and a
table that lists anything else does not check out. A song with speed tracks and no wash has a
table with 0 levels.

The player (sp-1ll): where a song speed's step lands, a song with a grid that carries the step
plays that step's tracks at x 1 (whole frames, no resampling: x 1's cost, so the step is not
refused for the speed), its stems and its wash; a place of the song is frame f × 65536 / q of the
track. A song without the step is resampled. Bit 7 (pitch kept) is read and not acted on.

**The table's blocks**: T tracks (the wash's N × W and the speed tracks, by the header: steps ×
(stems + N × W)) take 1 block for T ≤ 28 and 1 + ceil((T − 28) / 31) for more; the table is the
song's last blocks.

After the last speed track and before the table: one empty block (zeros) where the song has 2
wash tracks or more (levels × washed stems, header byte 499) and the speed tracks' blocks plus
the table's blocks past its first together divide by that count; none otherwise. So from the
header alone: speed blocks S (the sum of the tracks' blocks), table blocks B, pad P (0 or 1 by
that rule), the wash's tracks in what is left between the note track's end (or the stems') and
the last S + P + B blocks. The player takes the speed tracks and the wash whole or not at all:
fewer blocks than S + P, a wash that does not check out beside speed tracks, or (no wash) blocks
left over: the song plays with neither, dry and resampling.

The header is the player's authority and the table is the studio's: the player places every
track from the header and never reads the table, so a table damaged in place (its CRC, its
counts, a zeroed block) does not change what plays. `tools/sprl_song.py pack` makes no wash
(it bakes speeds); the two packers are equal on stems and speeds.

A player from before byte 199 takes all between the note track and the song's last block for the
wash, one length a track, and only where that divides by the track count. What it sees there past
the wash's own tracks is S + P + B − 1 blocks. With 2 wash tracks or more the pad block sees to
it that this does not divide (it is 1 past a multiple, and the wash's own blocks are a multiple):
that player plays the song dry, resampling at every speed. With one wash track (one level, one
washed stem) it always divides: that player finds the wash track where it is, with a length that
takes in the speed tracks and the table's further blocks; it reads only blocks that hold a frame
of the song, and those are the wash track's own, so it plays the wash as packed, and resamples at
every speed. In neither case does it play a speed track or read the table as sound.

An older song has one track a level for all its washed stems together (magic `SP1LBAK1`, header
byte 499 the track count): it plays dry on this player (its tracks do not divide into a track a
stem, or are too short for it; one washed stem alone: its tracks are its levels, as here) and the
studio does not read its table; bake it again.

A reader ignores the bakes of a song whose table does not check out (magic, count, crc, extents).

**Chord sound** (offset 120). Type: 0 pad, 1 pluck, 2 slice, 3 stem harmonizer, 4 stem
arpeggio, 5 sample (RAM), 6 sample (streamed). Params, each 0 = the default:

| Param | Meaning |
|---|---|
| 0 | tone: brightness (pad filter / pluck excitation), 0 = 128 |
| 1 | attack, x 4 ms (0 = pad 32 ms, others 4 ms) |
| 2 | release, x 8 ms (0 = pad 400, pluck 320, stem 160 ms) |
| 3 | pad: detune / 8 cents (0 = 8); pluck: decay x 16 ms (0 = 2 s) |
| 4 | level / 255 (0 = 180) |
| 5 | voicing center, MIDI note (0 = 60) |
| 6 | strum spacing, ms (0 = 15) |
| 7 | arp rate bits 0-3 (0 1/16; 1-8 = 4 bars, 2 bars, 1 bar, 1/2, 1/4, 1/8, 1/16, 1/32), bit 4 triplet |
| 8 | arp pattern bits 0-1 (up, down, up-down, random), bits 2-3 octaves - 1 |
| 9 | vol+ pick: 0 sus4, 1 sus2, 2 add9, 3 6th, 4 power |
| 10 | vol- pick: 0 flip major / minor, 1 dim, 2 power |
| 11 | stem source role + 1 (0 = vocals) |
| 12 | rocker hold: 0 the set's default, 1 chords, 2 arpeggiator, 3 ratchet |
| 13 | bend range, semitones (0 = 2) |
| 14 | note use: bits 0-2 confidence threshold (0 = 4), bit 3 off (parallel intervals) |

**Note track** (`notes start` blocks from the song start, `notes len` blocks; `notes bits`
bits 0-3 = the stems analyzed, bit 4 = 50 ms segments, else 1/16 beat on the song's grid).
Block 0 (`sprl_notes_hdr`): char magic[8] = `SP1LNTK1`, u32 segments per stem, i8 tuning cents,
3 × 0, 4 × {u16 start, u16 len} (blocks from the extent start, 0 = not analyzed), u32 crc32 of
blocks 1 .. len - 1, zero to 512. Each stem's track starts on a block, one byte per segment:
bits 0-3 pitch class 0-11 (15 = no note), bits 4-6 confidence 0-7, bit 7 = 0. Segment k of a
gridded song covers song frames from downbeat + (k - ceil(downbeat / L)) × L, L = 1/16 beat;
of a song without a grid, k × 2400. Readers ignore a track whose header does not check out.

**Chain record** (`chain[i]`, stem i's effect chain, 48 B; all zero = the default chain:
filter, color, an empty node, space with their default params):

| Off | Field |
|---|---|
| 0 | flags: bit0 custom (0 = default chain, the rest ignored), bits 1-2 crossover (0 off, 1 LR2, 2 LR4), bits 3-5 split position (0 = before node 1 .. 4 = after node 4) |
| 1 | crossover frequency (log 40 Hz - 2 kHz) |
| 2 | node types, 4 × 4 bits, node 1 in the low nibble of byte 2: 0 empty, 1 filter, 2 color, 3 was granular (read as empty and off: granular plays in the granular pad mode only), 4 space (the echo-verb), 5 auto-wah, 6 whammy |
| 4 | bits 0-3: node on at start |
| 5 | blend (0 clean, 255 effected) |
| 6 | chance grid, 4 × 4 bits: 0 1/32, 1 1/16, 2 1/8, 3 1/4 beat, 4 1 beat, 5 1 bar |
| 8 | node params, 4 × 9 u8: page 1 f1-f4, page 2 f1-f4, vol |
| 44 | u8 + u8, no longer read (were granular's capture source and texture), u16 preset tag (display only) |

Granular texture (byte 45; 0 = none, the grains as before it), 2 bits each, drawn per grain at its start: bits 0-1 timing jitter of the grain interval (off, ±25, ±50, ±100 %), bits 2-3 spread (per-grain pan ±0.25, ±0.5, ±1 with a level down to -1.2, -2.5, -6 dB), bits 4-5 pitch scatter (±0.3 st, ±3 st, octaves -12 / 0 / +12), bits 6-7 reversed grains (1 in 4, 1 in 2, all). Records written before it hold 0.

**Macro record** (`macro[i]`, stem i's flavor macro, 25 B): byte 0 flags (bit0 custom, 0 =
the stem role's default, the rest ignored; bit1 springs back to 0 when Function is released,
ignored from sp-1ll 0.17.0: every macro latches; bit2 v2 layout below; bits 3-7 in v2: the
preset id, display only: 0 none, 1 wash, 2 dub, 3 close, 4 lift, 5 throw; 5 was full rip).

v1 (bit2 0): 4 targets of 6 B: byte 0 kind (bits 6-7: 0 node param, 1 slot param, 2 beat
repeat length, 3 empty) + node 1-4 (bits 0-1) + param (bits 2-5: p1-p8, vol; slot params 0
blend, 1 send, 2 filter DJ value, 3 pan (sp-1ll 0.19.0: an offset on the stem's pan, 128 = none,
0 / 255 = -2 / +2 the whole width, clamped; older firmware drops the target)); byte 1 curve (0 lin, 1 exp, 2 sq, 3 sqrt, 4 step4, 5 step8;
exp plays as lin); byte 2 / 3 the zone t0 / t1 over the fader travel (t0 = t1 = 0: all of it);
byte 4 / 5 from / to, over the param's u8 range.

v2 (bit2 1, sp-1ll 0.17.0; older firmware reads it as v1 and gets other targets): 6 targets of
4 B: byte 0 as v1; byte 1 bits 0-3 curve (as v1), bits 4-7 zone index; byte 2 / 3 from / to. The
zones, [start, end] in eighths of the travel (t = (k × 255 + 4) / 8 in u8): 0 [0,8], 1 [0,4],
2 [4,8], 3 [0,2], 4 [2,4], 5 [4,6], 6 [6,8], 7 [0,6], 8 [2,8], 9 [2,6], 10 [0,1], 11 [1,8],
12 [4,7], 13 [6,7], 14 [7,8], 15 [3,8]. An empty target: byte 0 = 0xC0.

Params are u8 with 128 = center for the bipolar ones (filter DJ / cutoff). sp-1ll reads both
layouts; it writes neither (the studio writes v2).

### 12.3 ADPCM block

512 bytes = 505 stereo frames. Bytes 0-7: per channel (left, then right) i16 predictor, u8
step index (0-88), u8 0; that predictor is frame 0. Bytes 8 + k, k = 0..503: frame k + 1, low
nibble left, high nibble right. Standard IMA step and index tables. The last block of a stem
is padded with silence. Encoders may search start indices (the reference tries the carried
index -4..+4 in steps of 2 per channel and block, `apps/sp-1ll/engine/adpcm.c`); decoders
only follow the format. Test vectors: `apps/sp-1ll/engine/tests/vectors`.

### 12.4 Set record

The catalog entry with flag 0x10 (one at a time; an upload replaces it): uid = block 0's crc32 (its bytes
508-511), title "set". Writers: `tools/sprl_song.py` (`set_record`, `set_from_json`) and the studio
(`tools/web/sp-1ll/set.mjs`), byte-equal. Little endian; unused bytes 0. A record of one block
(lanes and settings only) is valid. sp-1ll checks block 0's crc (bad: no set, the catalog's
songs are the set list), then the items' crc (bad: the catalog's songs).

Block 0:

| Offset | Field |
|---|---|
| 0 | magic `SP1LSET1` |
| 8 | 4 lane records, 16 B each (below) |
| 72 | u8 transient threshold (0.5 dB steps, 0 = +6 dB) |
| 73 | u8 transient floor (-dBFS, 0 = 40) |
| 74 | u8 snap: 0 device default, 1 on, 2 off, 3 loose (a press within the late window before a grid point acts at the press too; firmware before this value: off) |
| 75 | u8 snap grid: 0 default, 1 + (1/4, 1/8, 1/16, 1/32, then the same as triplets) |
| 76 | u8 late window, ms (0 = default) |
| 77 | u8 rocker hold: 0 default, 1 chords, 2 arpeggiator |
| 78 | u8 chord source: 0 default, 1 song, 2 track select, 3 last touched |
| 79 | u8 pickup hint: 0 default, 1 on, 2 off |
| 80 | u32 project tempo, BPM Q16.16 (0 = none: the lead's tempo) |
| 84 | u8 granular capture: 0 default, 1 stereo, 2 mono |
| 85-88, 90 | reserved for later phases (written, not read yet): nudge step ms, LED brightness %, live tempo (1 tap, 2 track), charge from host (1 on, 2 off); 90 live chord key (0x40 + key byte, §12.2) |
| 89 | u8 master record: 0 default (off), 1 on, 2 off (§12.5) |
| 91 | u8 scene transition, a scene's take all: 0 default (roll), 1 roll (one slot a bar from the next bar, in the lead's roll order, 1-beat crossfades), 2 all on the bar (every slot's 1-beat crossfade from the next bar), 3 cut (every slot on its new source at the next bar, no crossfade). Stopped: every slot at once |
| 92 | u16 set-list item count (0-256) |
| 94 | u8 scene count (0-16) |
| 95 | u8 key routing, for a broken vol key: 0 stock (default), 1 vol+ out, 2 vol- out (the other key taps its own action and holds the broken one's; restart = Track 2 + Track 3 + the working key 2 s; sp-1ll README "key routing"). Other values: stock |
| 96 | 8 saved shapes, 8 B each: p1-p4, morph, rate (bit 3 triplet), 0, 0 (the studio's; the device reads lane records only) |
| 160 | u32 crc32 of the items (count x 16 B, from block 1) |
| 164 | u8 Function + Track pad mode (sp-1ll 0.20.0), 0 default (chords): 1 chords, 2 hot cues, 3 loop-roll pads, 4 stem stabs, 5 punch pads (the fx throws of 0.20.0), 6 key pads. sp-1ll 0.20.0 plays 1, 2, 3, 5; 4, 6 and others: chords; 7 granular on the master mix |
| 165 | u8 home rocker tap with no Play loop on: 0 default (the cue), 1 nothing, 2 cue next (fwd) / previous (rwd) item. With the Play loop on the tap is the loop's length (rwd half, fwd double) |
| 166 | u8 rocker tap after a chord strike: 0 default (strum), 1 strum, 2 voicing walk (inversion up fwd / down rwd), 3 octave up / down, 4 bass walk (not played yet: strum) |
| 167 | u8 rocker hold after a chord strike: 0 default (the rocker hold setting, 77), 1 the same, 2 ratchet (the chord struck again every step; over 77) |
| 168 | u8 snap swing, the 1/16 grid's off points later: 0 default (straight), 1 straight, 2-5 = 1-4 twelfths of a step (54, 58, 62, 66 % of the 1/8) |
| 169 | u8 chord layout: 0 steps (a set from before this byte), 1 steps (Function + Track n = degree n, pairs 1+2 / 3+4 / 2+3 = 5 / 6 / 7), 2 wide (Tracks 1-4 = degrees 1, 4, 5, 6, the pairs 2 / 3 / 7). The packers write 2 unless the set says steps |
| 170 | u8 chord replaces: 0 off (a set from before this byte), 1 off, 2 other: while a chord sounds, the slot playing the lead song's "other" stem (none: the chord source slot, else slot 4) is cut and comes back when the chord ends. The packers write 2 unless the set says off |
| 171 | u8 chord fader 3, fader 3 with Function held after a strike: 0 bend (a set from before this byte), 1 bend, 2 filter (a resonant low-pass on the chord alone, top = open). The packers write 2 unless the set says bend |
| 172 | u8 Function + rwd held: 0 default (nothing), 1 nothing, 2 the brake (a granular set brakes whatever this says: the brake lift; a chord set's Function + rocker is the chords'). Function + rwd / fwd tapped is the song speed either way |
| 173 | u8 the baked wash's layer (a granular set playing a song with bakes, §12.2): 1 = the devices' settings below are set, 2 = and each device's second scene is a sound of its own (older firmware reads 2 as 0), else the device's own |
| 174 | u8 the wash's entry (Function + fwd held, the wash off) in quarter beats, 1-64; 0 default (4: a beat) |
| 175 | u8 the entry's level with fader 2 at its bottom: 0 default (the deepest bake), 1-8 that bake (the song's last when it has fewer) |
| 176 | u8 granular hold (the granular pad mode's Track 4): 0 default (hold the song), 1 hold the song (the songs loop from the next bar line), 2 leave the song (freeze: the window holds, the stems stop, the return is to the bar it began in) |
| 177 | u8 the held loop's length: 0 default (4 bars), 1 = 4 bars, 2 = 2 bars, 3 = 1 bar |
| 178 | the ring in the wash's layer, 7 B: pitch, decay, tone, wet, waves, noise, rate (read when 173 = 1 or 2): the device with its amount all the way up. A device's two scenes are the two halves of that one range (the first: the fader's travel from nothing to half; the second: nothing at the fader's bottom 8 of 255, then from 128 of 255 to all); with 173 = 2 each scene is its own sound over the fader's whole travel. 185-191: the second scene's ring (173 = 2), else 0 and not read |
| 192 | the granular mode's map, 7 records of 41 B (faders 1-4, then Track 1-3), to 478. A record: u8 flags (bit 0 this record is set, else the device's default for that control; bit 1 a fader: bipolar, an action: latched), then 10 targets of 4 B: u8 param (0 playhead, 1 mix, 2 size, 3 pitch, 4 spread, 5 feedback, 6 tone; the band bank: 7 pitch, 8 decay, 9 tone, 10 wet, 11 waves, 12 wave rate, 13 noise, 14 noise rate; tape color on the master: 15 drive, 16 wow, 17 crush, 18 tone; the echo-verb on the master: 19 mix, 20 decay, 21 tone, 22 smear, 23 time; the cloud: 24 scan (255 = the song's speed, the read point a fixed way behind; below it falls behind and bounces between the window's ends), 25 reverse (a grain's chance), 26 intervals (a grain's chance of an octave or a fifth), 27 drift, 28 density (1 .. 8 grains at once, 109 = 4), 29 keep (sound on sound: the share of the window's last turn that stays under the input, 255 = 0.975); 30 and up: no target), u8 zone index << 4 | curve (as a v2 macro target), u8 from, u8 to (sp-1ll README "granular mode") |
| 479 | the color and the space in the wash's layer, 9 B: color drive, wow, crush, tone, then space decay, tone, smear, time, wet (read when 173 = 1 or 2). 488-496: the second scene's (173 = 2), else 0 and not read |
| 497 | u8 the color's noise in the wash's layer (read when 173 = 1 or 2). 499: the second scene's (173 = 2), else 0 and not read |
| 500 | u8 what the color and the space of the wash's layer are on: 0 default (the whole mix), 1 the whole mix, 2 the wash only (the bake, after its ring) |
| 501 | the wash's movers, 3 records of 2 B, to 506 (a granular set; older firmware does not read them): byte 0 = shape (bits 0-2: 0 off, 1 sine, 2 saw, 3 square with eased edges, 4 random, a glide from one cycle's value to the next) and amount (bits 3-7, 0-31; 0 off); byte 1 = target (bits 0-2: 1 the washed stems' level, down by up to 12 dB at amount 31; 2 their pan, odd and even slots opposite ways; 3 their DJ filter, toward the low-pass; 4 the space's wet, 5 the color's drive, wow and crush, 6 the ring's wet: each down from where its fader has it and back, by up to the amount, never above it) and period (bits 3-7: 0.3 s x 200^(n / 31), 0.3 s to 60 s). They run on the engine's block count: a loop, a seek, a level change or a stop does not reset them. All 0 (a set from before these bytes): none. A set that names none (`wash.movers`) has none; a mover given a `null` shape or target is off (shape 0, target 0), not given: a sine, the level |
| 498 | reserved: 0, not read (was a song change setting of the wash; a washed stem's bake is in its slot and changes song with it) |
| 508 | u32 crc32 of bytes 0-507 |

Lane record (16 B): u8 source (0 off, 1 shape, 2 follow, 3 random, 4 envelope); u8 rate (0-7 =
4 bars .. 1/32, bit 3 triplet); i8 depth (-8..8, eighths); u8 binding (0 none, 1 volume, 2 DJ
filter, 3 send, 4 blend, 5 macro, 6 node param, 7 chord, 8 pan (sp-1ll 0.19.0: an offset, depth 8
= +/-1 around the stem's pan, as the DJ filter's range 2; older firmware leaves the lane off));
u8 slot (0-3, 4 = all slots: volume, DJ, send, blend, pan; a node
binding on 4 = that effect on the master, node = its type 1-6); u8 node; u8 param (chord: 0
level, 1 tone); u8 p1-p4; u8 morph; 3 source bytes; 0.

Blocks 1-8, the set list, 32 items a block (16 B): u8 kind (0 separator, 1 song, 2 scene, 3
jam: uid = its id in the pool (§12.5); a jam not in the pool is skipped), u8 arg (song: role swap, slot n takes the stem of role
`arg >> 2n & 3`, 0 = none; scene: its index), u16 0, u32 uid, u32 start, u32 len (a song's
catalog extent; a song whose header crc is not the uid is skipped; 0x2144DF1C, written before 0.18.0, matches any).

Blocks 9-24, the scenes (one block each, only as many as the count): magic `SP1LSCN1`; at 8,
4 slots x 16 B: u32 uid, u32 start, u32 len (0 = empty: the slot keeps what plays, as a song
that is gone), u8 stem (role 0-3),
u8 flags (1 reverse, 2 half speed, 4 keep the slot as it is, 8 chain override), u8 macro
position, 0; 72 u32 BPM Q16.16 (0 = the lead's; ignored under a project tempo); 76 u8 lead
slot (255 = by majority); 77 u8 loop (0 keep, 1 off, 2+ on, a beat x 2^(loop - 7)); 78 u8 lane
override mask; 80 4 chain records (48 B, §12.2) for the slots with flag 8; 272 4 lane records
(the masked ones replace the set's lanes); 508 u32 crc32 of bytes 0-507. A scene sets no
volume.

### 12.5 Jam pool

The catalog entry with flag 0x08 (one at a time), title "jams": an extent the studio allocates
(`jam.mjs` `createPool`, `sprl_song.sim_put_pool`) with its blocks 0-1 zeroed. It is the only
part of the song data sp-1ll writes: its eMMC write windows are the app store's and this
extent, set once at boot. sp-1ll formats a pool with no valid header. Block numbers below are
pool-relative; little endian; crc32 = zlib's; crc16 = CCITT-FALSE (poly 0x1021, init 0xFFFF).

Blocks 0 and 1, the header copies (written alternately, by seq parity; the newer valid one
counts, seq compared with wrap as §12.1): magic `SP1LJPL1`; 8 u32 seq; 12 u32 write pointer
(the first free block, >= 66); 16 u32 jam count (<= 256); 20 u32 next jam id; 24 u8 the
active index copy (0, 1); 28 u32 crc32 of the active index (count x 64 B); 508 u32 crc32 of
bytes 0-507.

Blocks 2-33 and 34-65, the index copies: 64 B a jam, oldest first: u32 id; u32 start block; u32
length in blocks; u8 0; u8 flags (bit 0: recovered after a power cut, bit 1: master audio); u16 0; u32 duration
(2 ms blocks, 0 = unknown); u32 seed; u32 playback version (below); u32 the uid of the first song; 32 name, 16 B
UTF-8 ("jam NNN"); 48-63 0. Index flags bit 3: an overdub, bit 4: edited in the studio (sent back).

The playback version (index 24, header 16) is sp-1ll's `ENG_PLAY_VER` (engine.h), raised with
every change that makes a recorded log replay differently. Every jam is listed and plays; one of
another version may sound different (sp-1ll prints `jam N: playback version ...` at its take, the
studio marks it). Jams recorded before 0.15.0 carry the crc32 of their image instead (never a
current version). The studio's renderer has the same version (`jam.mjs` `PLAY_VER`); a jam it
edits is stamped with it.

Data from block 66, jams back to back (a full pool takes no more). A jam:

- block 0, the header: magic `SP1LJAM1`; 8 u8 version 1; 9 u8 flags (bit 0: master audio, bit 1:
  an overdub, bit 2: edited in the studio); 12 u32 id; 16 u32 playback version; 20 u32 seed; 24 u32 the engine's block count at
  the start; 28 u32 the parent jam's id (an overdub's source; else 0); 32 u8 song count (4); 36
  4 x u32 song uids (slot order, 0 = empty); 508 u32 crc32 of bytes 0-507.
- block 1, the start state: the scene layout (§12.4: slots at 8 with their song extents, flags
  1 reverse, 2 half, 8 chain, 16 cut, 32 waiting; lead 76; loop 77 = 1; lane mask 78 = 15;
  chains 80; lanes 272) with magic `SP1LJST1` and from 336: i64 master clock (frames); i64 grid
  origin and i64 beat length (Q32.32 frames); u32 block count at the start; u32 tap tempo; u32
  seed; u32 project tempo; u16 read rate; u16 cued item; u8 master volume; u8 grid origin kind;
  u8 beats per bar; u8 flags (1 playing, 2 started, 4 master record: voices 7-8 and their read
  and CPU room reserved, the replay admits under the same reserve; 8 a USB-MIDI clock holds the
  tempo: its taps nack and its CPU is reserved); u8 chord source; u8 pad mode (0-5: chords, hot
  cues, loop rolls, stabs, punch pads, key pads; the set's at the start, so a replay plays the mode it
  was recorded in; 0 in older jams); u8 rocker settings (bit 6: 1 Function + rwd held is the brake; bit 0 tap: 1 nothing (0 the cue); bits 1-2 armed tap:
  0 strum, 1 voicing walk, 2 octave); u8 chord settings (bit 0 layout: 1 wide; bit 1 chord
  replaces: 1 other; bit 2 chord fader 3: 1 filter; 0 in older jams: steps, off, bend); from 388, per slot 28 B:
  i64 song position, u32 its fraction, f32 volume, f32 macro, u16 fader, u16 its pickup
  reference, u16 last touch, u8 punch depth (of 255; 0 = never set: full, and older jams), 1 × 0; 500 u8 the song speed's step + 4 (1-7: an octave, a fifth, a fourth down, x 1, a fourth, a fifth, an octave up; 0 in older jams: x 1), 501 u32 the master tempo the steps scale (Q16.16); 508 u32 crc32 of bytes 0-507.
- blocks 2.., the log: an 8 B head (u16 jam id, u16 block seq from 0, u16 crc16 of the 504 B
  payload, u16: bits 0-8 bytes used, bits 9-15 the master audio blocks that follow this block,
  0-127) and up to 504 B of events. The next log block is the one after those audio blocks. The
  log ends at the first block whose head does not match.
- master audio (jam flag bit 0): the output after the limiter from the jam's first block to the
  block before its end, IMA-ADPCM in the §12.3 block layout (505 frames, 512 B), encoded greedy
  (the step index carried from block to block, no search; `adpcm_enc_frame`,
  `sprl_song.encode_greedy`); the last block is padded with silence (the jam's length: its
  duration x 96 frames). Bytes 3 + 7 of a block (u16) = blocks the device dropped just before
  it (its write ring was full): silence of that length. The audio blocks a log block names are
  written before it, so a recovered jam keeps the audio of its last valid log block.

An event is a uleb128 block delta (2 ms blocks since the last event; the first since the
start), a code and its bytes:

| Code | Event |
|---|---|
| 0x00-0x13 | key `code >> 1` (engine key order) down (bit 0) or up; a down carries a zigzag uleb128 snap offset (frames from the press to where it snapped) |
| 0x14-0x17 | fader n, i8 change |
| 0x18-0x1B | fader n, u16 position (0-1023) |
| 0x1C | read rate, u16 blocks/s |
| 0x1D | the CPU guard refused a voice |
| 0x1E | a nack (an outcome, checked) |
| 0x1F | an underrun, u8 voice (an outcome) |
| 0x20 | checkpoint, u16 crc16 of the engine state (every 512 blocks) |
| 0x21 | the end |
| 0x22 | a USB-MIDI clock's tempo (an outcome, applied on replay), u32 BPM Q16.16; 0 = the clock let go (back to the project tempo or the lead's BPM over 2 bars) |
| 0x23 | a USB-MIDI transport change (an outcome, applied on replay): u8 kind (0 stop, 1 locate, 2 play from the located position, 3 play on from here), u16 position (16ths from bar 1), u16 frames the clock was ahead of the block |

The clock's own times are not logged: a replay applies its outcomes (0x22, 0x23) and ignores any
live MIDI, so it plays the same with or without a clock. A jam editor keeps them (they are not
re-decided) at their blocks.

Recording starts at the first block of a bar where nothing is held, pending or moving (on stop:
the next block) and re-seeds the engine's random streams from the seed; the replay starts a
fresh engine from the start state, feeds the log at its block times and compares checkpoints
and snap offsets. Live input during a replay is ignored but volume and the Function + Play tap.
A take while playing on a grid lands on the next bar (the mix plays on until then, then the
replay's start state); stopped, at once.

An overdub (a jam taken while a recording is armed; the arm waits while a jam is cued) replays
the jam and records a new one: its start state is the source's with flag 4 set (an overdub
holds voices 7-8 like the master record), its log every event the pass applied (the source's
and the hand's, in that order within a block; read rates the source's), the outcomes and
checkpoints of its own run. The first live event of a key or fader takes that control over:
the source's later events for it are not applied (nor logged). The pass ends at the source's
end, or the hand's Function + Play tap. The source jam is only read.

An edited jam (the studio's jam editor, `jamedit.mjs`) is an overdub with no hand, made by the
renderer: the edited keys and faders (faders as positions, 0x18-0x1B; outcomes and checkpoints
dropped) are the source log, the pass logs what it applied, its own outcomes and checkpoints.
Header flags 2 | 4, parent = the source's id, no master audio; an unedited save is the jam's
own bytes. The studio sends it back with JAM_COMMIT (§6) at the pool's free tail under the
pool's next id (index flags 8 | 16); the device plays it like any jam.

## 13. Status patterns (`sprl/status.h`)

One look on the 8 LEDs for "loading", "progress", "ready" and "error n", shared by the launcher,
every app and every mod. Defined once, in `sprl_status_frame()` (`sdk/lib/sprl/status_pat.c`):
the launcher calls it directly, apps reach it through the API below. LEDs in contract order:
0-3 = Track1-4 left to right, 4-7 = Play1-4 top down (§3 icon order). "Low" = 1/8 of full, the
launcher's normal "on" level.

| State | Pattern | Ends |
|---|---|---|
| loading | the progress wave over the four Track LEDs, for as long as it lasts; Play row dark | next call |
| progress `pct` | a breathing wave along the bar, like a charging light: the bar runs Track1-4 left to right, then the Play column bottom up (Play4 → Play1); `floor(pct × 8 / 100)` LEDs of it plus the next one breathe (below), each 260 ms behind the one before it; the rest dark; 100 = all 8 | next call |
| ready | all 8 full at once, fading to off over 400 ms | by itself; LEDs off, the app's again |
| error `code` | Track row = the code in binary at full, steady (Track1 = 8, Track2 = 4, Track3 = 2, Track4 = 1); the Play row blinks full, all four together, 250 ms on, 250 off | next call |

The breath: an eased fade up to full (500 ms), held at full (750 ms), an eased fade down (500 ms),
dark (250 ms), again: 2 s a breath. With one LED lit it is a single LED breathing; with more, the hold
overlaps between neighbors, so the wave rolls along the lit part of the bar.

They don't collide with the existing displays: the menu's slot view (steady low LEDs, a full
blinking cursor, a breathing page LED) and page flash (one full LED); the kit's exit
acknowledgment (all 8 at half, steady), restart countdown (all 8 blinking at 4 Hz) and power-off;
sp-1ll's nack (all 8 flash twice) and its entry / power-off sweeps (all 8 in turn). Loading and
progress never keep a LED steady and never blink hard (the menu has steady low LEDs and a blinking
cursor); error keeps its Track LEDs steady while all four Play LEDs blink together.

**Error codes** 1-15 (anything else shows as 15). 1-6 mean the same everywhere; 7 is reserved;
8-15 are the app's or mod's own.

| Code | `SPRL_ERR_*` | Meaning |
|---|---|---|
| 1 | `IO` | storage read / write failed (eMMC, internal flash) |
| 2 | `NOIMAGE` | nothing valid there (bad header, no image, no song) |
| 3 | `CORRUPT` | a hash or crc check failed |
| 4 | `NOTAPP` | not runnable here (no app tag, wrong ABI, refused mod) |
| 5 | `NOCARD` | no eMMC (init failed, card too small) |
| 6 | `NOMEM` | out of RAM or space |

**Launcher.** An install (§5) shows progress 0 while the card starts, then one step per page of
its three passes (hash the library image, copy, hash the flash): `done × 100 / (3 × pages)`.
The WDT is fed per page as before. A failed install shows its error code for 3 s (no card 5,
bad header 2, hash mismatch 3, no app tag 4, any read / write error 1), then the menu as before.
The launcher has no console: the code is on the LEDs only. The handoff (§2) is unchanged.

**SDK** (`CONFIG_SPRL_STATUS`, opt-in, needs the safety kit): `sprl_status_loading()`,
`sprl_status_progress(pct)`, `sprl_status_error(code)` (also prints `sprl: error <code>` on the
console) and `sprl_status_off()` from any context; `sprl_status_ready()` blocks the calling
thread for the 400 ms confirm and returns with the LEDs off and the app's. One thread at the
lowest preemptible priority (768 B stack) draws every 25 ms through `sprl_led_set()`, so the
kit's exit / restart / power-off displays win. It sleeps until the first call, so an app that
never calls one keeps its LEDs untouched. It runs only when nothing above it is runnable: a
loader that never blocks or sleeps freezes the frames (the WDT rules are unchanged).
Between a status call and ready / off, the app must not write the LEDs itself.

**Mods.** Compiled mods: the runtime makes the calls around table parsing and pool fills. Lua
mods (`apps/engine`): a `status` table in the host API wrapping the same four calls. Neither is
built yet.
