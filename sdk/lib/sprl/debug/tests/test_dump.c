/*
 * Host test: crash dump header + CRC (CONTRACTS.md §8). Expected CRCs come from Python
 * zlib.crc32 over the same bytes, so the C writer and tools/sprl_debug.py agree.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/sys/crc.h>
#include <sprl/debug.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* Bitwise IEEE CRC-32 (= zlib.crc32), standing in for Zephyr's lib/crc. */
uint32_t crc32_ieee_update(uint32_t crc, const uint8_t *data, size_t len)
{
	crc = ~crc;
	while (len--) {
		crc ^= *data++;
		for (int k = 0; k < 8; k++) {
			crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1));
		}
	}
	return ~crc;
}

uint32_t crc32_ieee(const uint8_t *data, size_t len)
{
	return crc32_ieee_update(0, data, len);
}

int main(void)
{
	uint8_t buf[sizeof(struct sprl_dump_hdr) + 4 + 4]; /* cap 4 + a guard */
	const struct sprl_dump_hdr *h = (const void *)buf;

	CHECK(crc32_ieee((const uint8_t *)"123456789", 9) == 0xCBF43926u);

	/* Whole payload, streamed in pieces like coredump_buffer_output(). */
	uint8_t big[sizeof(struct sprl_dump_hdr) + 16];
	const struct sprl_dump_hdr *hb = (const void *)big;

	memset(big, 0xAA, sizeof(big));
	sprl_dump_begin(big);
	sprl_dump_append(big, 16, (const uint8_t *)"1234", 4);
	sprl_dump_append(big, 16, (const uint8_t *)"56789", 5);
	sprl_dump_seal(big, 0x12345678u, 0x1000u);
	CHECK(memcmp(hb->magic, "SPRLDUMP", 8) == 0);
	CHECK(hb->version == 1 && hb->flags == 0 && hb->len == 9);
	CHECK(hb->tag_crc32 == 0x12345678u && hb->tag_size == 0x1000u);
	CHECK(memcmp(big + sizeof(*hb), "123456789", 9) == 0);
	CHECK(hb->crc32 == 0xdb1b6b86u);

	/* Truncation: cap 4, nothing written past it, flag set, CRC over what was kept. */
	memset(buf, 0xAA, sizeof(buf));
	sprl_dump_begin(buf);
	sprl_dump_append(buf, 4, (const uint8_t *)"12", 2);
	sprl_dump_append(buf, 4, (const uint8_t *)"3456789", 7);
	sprl_dump_append(buf, 4, (const uint8_t *)"x", 1);
	sprl_dump_seal(buf, 0x12345678u, 0x1000u);
	CHECK(h->len == 4 && h->flags == SPRL_DUMP_TRUNCATED);
	CHECK(memcmp(buf + sizeof(*h), "1234", 4) == 0);
	CHECK(buf[sizeof(*h) + 4] == 0xAA);
	CHECK(h->crc32 == 0x9ad204ddu);

	/* A second dump starts clean (begin resets len and flags). */
	sprl_dump_begin(buf);
	CHECK(h->len == 0 && h->flags == 0);

	printf(fails ? "dump tests: %d FAILED\n" : "dump tests: pass\n", fails);
	return fails != 0;
}
