/*
 * Internal (safety.c, tests/test_concmd.c): the console boot line (CONTRACTS §2d) as a plain
 * byte parser, so the host tests can drive it. Pure C + crc32_ieee, no kernel.
 *
 * A line is "sprl:boot-slot <n> <crc>": n = 0..63 in decimal without leading zeros, crc =
 * 8 lowercase hex digits of crc32_ieee("sprl:boot-slot <n>"). It ends at '\r' or '\n' and is
 * taken only whole: any other byte, a byte outside 0x20..0x7E or an overlong line spoils the
 * line up to its end.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SPRL_CONCMD_H_
#define SPRL_CONCMD_H_
#include <stdbool.h>
#include <stdint.h>

struct z_sprl_con {
	uint8_t len; /* bytes in buf (offset 0: the Renode gate reads it) */
	bool skip;   /* this line is spoiled: drop up to its end (offset 1) */
	char buf[32];
};

/* Feed one byte: the slot (0..63) when it ends a valid line, else -1. Zeroed = ready. */
int z_sprl_con_feed(struct z_sprl_con *c, char ch);

#endif
