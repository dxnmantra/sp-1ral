/*
 * Host test for the eMMC data block CRC16 table (sdk/lib/sprl/emmc_crc.h): equal to
 * crc16_itu_t(0, ...) (zephyr subsys/crc/crc16_sw.c, copied below) and to a bitwise CRC on
 * edge and pseudo-random 512-byte blocks, plus the CRC-16/XMODEM check value.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include "../emmc_crc.h"

static int fails;
#define CHECK(c)                                                                  \
	do {                                                                      \
		if (!(c)) {                                                       \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);       \
			fails++;                                                  \
		}                                                                 \
	} while (0)

static uint16_t itu_t(const uint8_t *src, size_t len) /* zephyr crc16_itu_t, seed 0 */
{
	uint16_t seed = 0;

	for (; len > 0; len--) {
		seed = (seed >> 8U) | (seed << 8U);
		seed ^= *src;
		++src;
		seed ^= (seed & 0xffU) >> 4U;
		seed ^= seed << 12U;
		seed ^= (seed & 0xffU) << 5U;
	}
	return seed;
}

static uint16_t bitwise(const uint8_t *p, size_t n)
{
	uint16_t c = 0;

	while (n--) {
		c ^= (uint16_t)(*p++ << 8);
		for (int b = 0; b < 8; b++) {
			c = (uint16_t)(c & 0x8000 ? c << 1 ^ 0x1021 : c << 1);
		}
	}
	return c;
}

int main(void)
{
	static uint8_t blk[512];
	uint32_t x = 12345;

	emmc_crc_init();
	/* the references: CRC-16/XMODEM check value, "123456789" -> 0x31C3 */
	CHECK(bitwise((const uint8_t *)"123456789", 9) == 0x31C3);
	CHECK(itu_t((const uint8_t *)"123456789", 9) == 0x31C3);
	memset(blk, 0, sizeof(blk));
	CHECK(emmc_crc(blk, 512) == itu_t(blk, 512));
	memset(blk, 0xFF, sizeof(blk));
	CHECK(emmc_crc(blk, 512) == itu_t(blk, 512));
	for (int t = 0; t < 2000; t++) {
		for (int i = 0; i < 512; i++) {
			x = x * 1103515245u + 12345u;
			blk[i] = (uint8_t)(x >> 16);
		}
		uint16_t c = emmc_crc(blk, 512);

		CHECK(c == itu_t(blk, 512));
		CHECK(c == bitwise(blk, 512));
		blk[x % 512] ^= (uint8_t)(1u << (x >> 9) % 8); /* one flipped bit is caught */
		CHECK(emmc_crc(blk, 512) != c);
	}
	CHECK(emmc_crc(blk, 4) == itu_t(blk, 4));
	if (fails) {
		printf("emmc_crc: %d FAILED\n", fails);
		return 1;
	}
	printf("emmc_crc: all passed\n");
	return 0;
}
