/*
 * Host test for the eMMC write windows (sdk/lib/sprl/emmc_win.c, sprl/emmc.h) and the song
 * region bounds (sprl/song.h, CONTRACTS §12): the installer's three windows, set-once, and
 * every block of the SP-1 card against an independent model.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdio.h>
#include <zephyr/kernel.h>
#include <sprl/emmc.h>
#include <sprl/song.h>
#include "../emmc_win.h"

static int fails;
#define CHECK(c)                                                                  \
	do {                                                                      \
		if (!(c)) {                                                       \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);       \
			fails++;                                                  \
		}                                                                 \
	} while (0)

#define CAP   7733248u            /* SP-1 SEC_COUNT (CONTRACTS §4) */
#define LIB   (CAP - 64u * 2048u) /* 7,602,176 */
#define AREA  (LIB - 16u * 2048u) /* 7,569,408 */
#define SLOT0 (AREA + 2048u)
#define SP1LL (AREA + 64u + 2u * 64u) /* sp-1ll's app-store window: owner % 31 = 2 (§11) */

int main(void)
{
	const struct sprl_emmc_window three[3] = {
		{SLOT0, CAP - SLOT0}, {8192u, AREA - 8192u - 8192u}, {SP1LL, 64u}};
	const struct sprl_emmc_window overlap[2] = {{100, 10}, {109, 5}};
	const struct sprl_emmc_window wraps[1] = {{0xFFFFFFF0u, 0x20}};
	const struct sprl_emmc_window four[4] = {{1, 1}, {3, 1}, {5, 1}, {7, 1}};
	const struct sprl_emmc_window touch[2] = {{SP1LL, 64u}, {SP1LL + 63u, 1}};

	/* song region bounds */
	CHECK(sprl_song_data_end(CAP) == 7561216u);
	CHECK(sprl_song_data_end(128u * 2048u) == 0);              /* <= 128 MiB: none */
	CHECK(sprl_song_data_end(128u * 2048u + 1) == 128u * 2048u + 1 - 80u * 2048u - 8192u);
	CHECK(sprl_song_inside(16384, 20000, 16384, 3616) && !sprl_song_inside(16384, 20000, 16384, 3617));
	CHECK(!sprl_song_inside(16384, 20000, 16384, 0) && !sprl_song_inside(16384, 20000, 0xFFFFFFFFu, 2));

	/* nothing set: every write refused */
	CHECK(!z_sprl_emmc_write_allowed(SLOT0, 1) && !z_sprl_emmc_write_allowed(16384, 1));
	CHECK(sprl_emmc_set_write_windows(three, 0) == -EINVAL);
	CHECK(sprl_emmc_set_write_windows(four, 4) == -EINVAL);     /* > SPRL_EMMC_WINDOWS */
	CHECK(sprl_emmc_set_write_windows(overlap, 2) == -EINVAL);
	CHECK(sprl_emmc_set_write_windows(touch, 2) == -EINVAL);    /* one block shared */
	CHECK(sprl_emmc_set_write_windows(wraps, 1) == -EINVAL);
	CHECK(!z_sprl_emmc_write_allowed(100, 1));                   /* refused = still none */

	CHECK(sprl_emmc_set_write_windows(three, 3) == 0);
	CHECK(sprl_emmc_set_write_windows(three, 3) == -EALREADY);   /* once per boot */
	CHECK(sprl_emmc_set_write_window(0, 1) == -EALREADY);

	/* every block of the card and past it */
	for (uint32_t l = 0; l < CAP + 64; l++) {
		bool want = (l >= 8192u && l < AREA - 8192u) || (l >= SLOT0 && l < CAP) ||
			    (l >= 7569600u && l < 7569664u);

		if (z_sprl_emmc_write_allowed(l, 1) != want) {
			CHECK(0);
			printf("  block %u\n", l);
			break;
		}
	}
	/* ranges: inside one window only, never across the gap, never wrapping */
	CHECK(z_sprl_emmc_write_allowed(8192, AREA - 16384u));
	CHECK(!z_sprl_emmc_write_allowed(8192, AREA - 16384u + 1));
	CHECK(!z_sprl_emmc_write_allowed(8191, 2));
	CHECK(z_sprl_emmc_write_allowed(SLOT0, CAP - SLOT0) && !z_sprl_emmc_write_allowed(SLOT0 - 1, 2));
	CHECK(!z_sprl_emmc_write_allowed(AREA - 8193u, 8192u + 2048u + 2));
	CHECK(!z_sprl_emmc_write_allowed(CAP - 1, 2) && !z_sprl_emmc_write_allowed(0xFFFFFFFFu, 2));
	CHECK(!z_sprl_emmc_write_allowed(8192, 0));
	CHECK(z_sprl_emmc_write_allowed(SP1LL, 64) && !z_sprl_emmc_write_allowed(SP1LL, 65));
	CHECK(!z_sprl_emmc_write_allowed(SP1LL - 1, 2) && !z_sprl_emmc_write_allowed(SP1LL + 63, 2));

	printf("%s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
	return fails != 0;
}
