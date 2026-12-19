/*
 * Host harness: the installer's real protocol core (inst.c + launcher core.c) on
 * stdin/stdout, with a fake eMMC. tools/sprl_install.py --dry-run drives it.
 *
 *   host STATE_FILE [CAPACITY_BLOCKS]
 *
 * STATE_FILE backs the 64 MiB library at file offset 0, the 16 MiB mod area below it
 * (CONTRACTS §9) at offset 64 MiB and the sp-1ll catalog + song region [8192, area) (§12) at
 * offset 80 MiB (sparse, created if missing), so separate tool runs see the same card. Reads
 * elsewhere return zeros; a write outside the 64 library slots, the 15 mod slots, the song
 * data, the two catalog copies and sp-1ll's app-store window (§11, in the area's first MiB)
 * aborts (exit 3). BOOT/EXIT print what the device would do to stderr and exit 0
 * after the response.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define _XOPEN_SOURCE 700
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "inst.h"

static int fd;
static uint32_t cap = 7733248u; /* measured SEC_COUNT (CONTRACTS §4) */

/* Computed here, not by inst.c: library = last 64 MiB, mod area = the 16 MiB below it. */
#define AREA_BLOCKS (16u * 1024u * 1024u / LK_BLOCK)

static uint32_t area(void)
{
	return cap - LK_LIB_BLOCKS - AREA_BLOCKS;
}

static bool in_lib(uint32_t lba)
{
	return lba >= cap - LK_LIB_BLOCKS && lba < cap;
}

static bool in_area(uint32_t lba)
{
	return lba >= area() && lba < cap - LK_LIB_BLOCKS;
}

/* sp-1ll catalog + song region [8192, area) (CONTRACTS §12), after the two above */
static bool in_songs(uint32_t lba)
{
	return lba >= 8192u && lba < area();
}

static off_t at(uint32_t lba)
{
	return in_lib(lba)    ? (off_t)(lba - (cap - LK_LIB_BLOCKS)) * LK_BLOCK
	       : in_area(lba) ? (off_t)(LK_LIB_BLOCKS + lba - area()) * LK_BLOCK
			      : (off_t)(LK_LIB_BLOCKS + AREA_BLOCKS + lba - 8192u) * LK_BLOCK;
}

static int h_read(uint32_t lba, uint8_t *b, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++, b += LK_BLOCK) {
		if (!in_lib(lba + i) && !in_area(lba + i) && !in_songs(lba + i)) {
			memset(b, 0, LK_BLOCK);
		} else if (pread(fd, b, LK_BLOCK, at(lba + i)) != LK_BLOCK) {
			return -EIO;
		}
	}
	return 0;
}

/* The 64 library slots (library MiB 0..63) and the 15 mod slots (area MiB 1..15). Never the
 * engine's state/store blocks (area MiB 0).
 */
static bool in_slots(uint32_t lba)
{
	return in_lib(lba) || (in_area(lba) && lba - area() >= 2048);
}

/* song data [16384, area - 8192), catalog copies [8192, 8225) and [8256, 8289) */
static bool in_song_writes(uint32_t lba)
{
	return (lba >= 16384u && lba < area() - 8192u) || (lba >= 8192u && lba < 8225u) ||
	       (lba >= 8256u && lba < 8289u);
}

/* sp-1ll's app-store window (CONTRACTS §11): area + 64 + (owner % 31) x 64, 64 blocks */
static bool in_store(uint32_t lba)
{
	static const char name[32] = "sp-1ll";
	uint32_t w = area() + 64u + lk_crc32(name, sizeof(name)) % 31u * 64u;

	return lba >= w && lba < w + 64u;
}

static int h_write(uint32_t lba, const uint8_t *b, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++, b += LK_BLOCK) {
		if (!in_slots(lba + i) && !in_song_writes(lba + i) && !in_store(lba + i)) {
			fprintf(stderr, "VIOLATION: write to block %u outside the library, the "
					"mod slots, the song region and sp-1ll's store\n",
				lba + i);
			exit(3);
		}
		if (pwrite(fd, b, LK_BLOCK, at(lba + i)) != LK_BLOCK) {
			return -EIO;
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	static const struct inst_io io = {h_read, h_write, NULL, NULL}; /* STATS: all 0 */
	static struct inst st;
	static uint8_t out[INST_OUT_MAX];
	int c;

	if (argc < 2) {
		fprintf(stderr, "usage: %s STATE_FILE [CAPACITY_BLOCKS]\n", argv[0]);
		return 2;
	}
	if (argc > 2) {
		cap = (uint32_t)strtoul(argv[2], NULL, 0);
	}
	fd = open(argv[1], O_RDWR | O_CREAT, 0644);
	if (fd < 0 || ftruncate(fd, (off_t)(LK_LIB_BLOCKS + AREA_BLOCKS + area() - 8192u) *
					    LK_BLOCK)) {
		perror(argv[1]);
		return 2;
	}
	inst_init(&st, &io, cap);
	/* STATUS sees a fixed, plausible device: the launcher started slot 0 after a soft reset
	 * (RESETREAS SREQ), and its state page says slot 0 with 7 app-area swaps.
	 */
	static struct sprl_lstate ls = {.selected_slot = 0, .swap_count = 7};

	lk_lstate_seal(&ls);
	st.lstate = &ls;
	st.handoff_valid = true;
	st.boot_reason = 1u << 2;
	st.image_slot = 0;
	while ((c = getchar()) != EOF) {
		size_t n = inst_rx(&st, (uint8_t)c, out);

		if (n == 0) {
			continue;
		}
		fwrite(out, 1, n, stdout);
		putchar(0);
		fflush(stdout);
		if (st.reboot) {
			fprintf(stderr, "sim: GPREGRET2=0x%02X, RESETREAS cleared, cold reboot -> "
					"launcher installs slot %d\n",
				st.reboot, sprl_gpregret2_slot(st.reboot));
			return 0;
		}
		if (st.exit) {
			fprintf(stderr, "sim: sprl_exit() -> GPREGRET2=0x%02X (OPEN_MENU)\n",
				SPRL_GPREGRET2_OPEN_MENU);
			return 0;
		}
	}
	return 0;
}
