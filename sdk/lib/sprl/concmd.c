/*
 * The console boot line (concmd.h, CONTRACTS §2d).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include <zephyr/sys/crc.h>
#include <sprl/abi.h>
#include "concmd.h"

#define PREFIX     "sprl:boot-slot "
#define PREFIX_LEN (sizeof(PREFIX) - 1)

static int line_slot(const char *s, size_t n)
{
	size_t i = PREFIX_LEN;
	uint32_t slot = 0;

	if (n < PREFIX_LEN || memcmp(s, PREFIX, PREFIX_LEN) != 0) {
		return -1;
	}
	while (i < n && i - PREFIX_LEN < 2 && s[i] >= '0' && s[i] <= '9') {
		slot = slot * 10u + (uint32_t)(s[i++] - '0');
	}
	if (i == PREFIX_LEN || (s[PREFIX_LEN] == '0' && i - PREFIX_LEN > 1) ||
	    slot >= SPRL_BOOT_SLOTS || n != i + 9 || s[i] != ' ') {
		return -1;
	}
	uint32_t crc = crc32_ieee((const uint8_t *)s, i);

	for (int k = 0; k < 8; k++) {
		if (s[i + 1 + k] != "0123456789abcdef"[(crc >> (28 - 4 * k)) & 0xFu]) {
			return -1;
		}
	}
	return (int)slot;
}

int z_sprl_con_feed(struct z_sprl_con *c, char ch)
{
	if (ch == '\r' || ch == '\n') {
		int slot = c->skip ? -1 : line_slot(c->buf, c->len);

		c->len = 0;
		c->skip = false;
		return slot;
	}
	if (c->skip) {
		return -1;
	}
	if (ch < 0x20 || ch > 0x7E || c->len == sizeof(c->buf)) {
		c->skip = true;
		return -1;
	}
	c->buf[c->len++] = ch;
	return -1;
}
