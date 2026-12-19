/* Internal (emmc.c, CONFIG_SPRL_EMMC_SPIM): the eMMC data block CRC16, the same value as
 * crc16_itu_t(0, p, n) (poly 0x1021, MSB first, seed 0), one lookup in a 512-byte RAM table
 * per byte instead of crc16_itu_t's ~11 shifts and XORs. emmc_crc_init() once before use.
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

static uint16_t emmc_crc_tab[256];

static inline void emmc_crc_init(void)
{
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i << 8;

		for (int b = 0; b < 8; b++) {
			c = c & 0x8000 ? c << 1 ^ 0x1021 : c << 1;
		}
		emmc_crc_tab[i] = (uint16_t)c;
	}
}

/* n: a multiple of 4. Bits above 15 of c are junk; the index only uses bits 8..15. */
static inline uint16_t emmc_crc(const uint8_t *p, size_t n)
{
	uint32_t c = 0;

	for (const uint8_t *e = p + n; p < e; p += 4) {
		c = c << 8 ^ emmc_crc_tab[(c >> 8 ^ p[0]) & 0xFF];
		c = c << 8 ^ emmc_crc_tab[(c >> 8 ^ p[1]) & 0xFF];
		c = c << 8 ^ emmc_crc_tab[(c >> 8 ^ p[2]) & 0xFF];
		c = c << 8 ^ emmc_crc_tab[(c >> 8 ^ p[3]) & 0xFF];
	}
	return (uint16_t)c;
}
