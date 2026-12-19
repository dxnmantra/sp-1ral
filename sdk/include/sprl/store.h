/*
 * sp-1ral SDK: app store (CONFIG_SPRL_STORE, CONTRACTS §11). One small record per app on the
 * eMMC, in a fixed 32 KiB window inside the unused part of the mod area's first MiB: never
 * below it, never in the engine's blocks, the mod slots or the image library.
 *
 *   area   = capacity - 64 MiB (library) - 16 MiB (mod area)        (CONTRACTS §4, §9)
 *   window = area + 64 + (owner % 31) x 64 blocks, 64 blocks each   -> [area + 64, area + 2048)
 *   owner  = crc32 of the app's name, NUL-padded to 32 bytes (the .sprl header's name field)
 *
 * A window holds two copies of 32 blocks; block 0 of a copy is its header, the data follows.
 * A save writes the copy not holding the newest record, data first and header last, so a save
 * cut short (power loss, deadline) leaves the previous record. A copy whose header is not
 * ours (magic, owner, header crc, length) or whose data fails its crc is ignored: a blank,
 * corrupt or foreign window reads as empty.
 *
 * Two apps whose owners land in the same window share it: each sees the other's record as
 * empty, and a save may overwrite it.
 *
 * Main-thread use only (emmc.h has one caller at a time). sprl_store_init() sets the eMMC
 * write window to the app's window, once: an app using the store must not set its own.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SPRL_STORE_H_
#define SPRL_STORE_H_

#include <stddef.h>
#include <stdint.h>
#include <sprl/abi.h>
#include <sprl/emmc.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SPRL_STORE_LIB_BLOCKS (64u * 1024u * 1024u / 512u) /* CONTRACTS §4 */
#define SPRL_STORE_MIN_CAP    (128u * 1024u * 1024u / 512u) /* usable card: > 128 MiB (§6) */
#define SPRL_STORE_OFF        64u  /* first window, blocks above area */
#define SPRL_STORE_WINDOWS    31u
#define SPRL_STORE_BLOCKS     64u  /* per window: two copies */
#define SPRL_STORE_COPY       32u  /* per copy: header block + 31 data blocks */
#define SPRL_STORE_MAX        ((SPRL_STORE_COPY - 1u) * 512u) /* 15,872 bytes of data */
#define SPRL_STORE_MAGIC      "SPRLAPP1"

BUILD_ASSERT(SPRL_STORE_OFF >= 16u, "above the engine's state and store blocks");
BUILD_ASSERT(SPRL_STORE_OFF + SPRL_STORE_WINDOWS * SPRL_STORE_BLOCKS == SPRL_MOD_SLOT_BLOCKS,
	     "ends where mod slot 0 starts");
BUILD_ASSERT(2u * SPRL_STORE_COPY == SPRL_STORE_BLOCKS, "two copies per window");

struct sprl_store_hdr { /* at the start of a copy's block 0; the rest of that block is 0 */
	char magic[8];
	uint32_t owner;
	uint32_t seq;     /* the newer of two valid copies has the higher (wrapping) seq */
	uint32_t len;     /* data bytes, <= SPRL_STORE_MAX */
	uint32_t crc;     /* crc32 of the data */
	uint32_t hdr_crc; /* crc32 of the 24 bytes before */
} __packed;
BUILD_ASSERT(sizeof(struct sprl_store_hdr) == 28, "CONTRACTS §11");

/* First block of the window of `owner` on a card of `capacity` blocks; 0 = no store (card
 * <= 128 MiB). Pure (host-tested).
 */
static inline uint32_t sprl_store_window(uint32_t capacity, uint32_t owner)
{
	if (capacity <= SPRL_STORE_MIN_CAP) {
		return 0;
	}
	return capacity - SPRL_STORE_LIB_BLOCKS - SPRL_MOD_AREA_BLOCKS + SPRL_STORE_OFF +
	       (owner % SPRL_STORE_WINDOWS) * SPRL_STORE_BLOCKS;
}

/* Card up, window picked for `name` (1-31 bytes) and set as the eMMC write window.
 * 0, -EINVAL (name), -ENODEV (card too small), -EALREADY (a write window was already set),
 * or the driver's -errno (no card). Without a 0 here the others return -ENODEV.
 */
int sprl_store_init(const char *name);

/* As sprl_store_init, with one more write window the app writes itself (sp-1ll: its jam
 * pool, inside the song data): both set at once, disjoint (-EINVAL otherwise). extra NULL =
 * sprl_store_init.
 */
struct sprl_emmc_window;
int sprl_store_init_win(const char *name, const struct sprl_emmc_window *extra);

/* The newest valid record into buf: its length (0 = empty: blank, corrupt, another app's,
 * or longer than max), or -errno (read error).
 */
int sprl_store_load(void *buf, size_t max);

/* Replace the record with len bytes (<= SPRL_STORE_MAX). No block is started once
 * k_uptime_get() >= deadline (ms): -ETIMEDOUT, the previous record stays. Worst case
 * deadline + one block write (SPRL_EMMC_WRITE_BLOCK_MAX_MS). 0 or -errno.
 */
int sprl_store_save(const void *buf, size_t len, int64_t deadline);

#ifdef __cplusplus
}
#endif

#endif /* SPRL_STORE_H_ */
