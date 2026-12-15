/*
 * Crash dump buffer format (CONTRACTS.md §8). No kernel calls: also built by tests/run.sh.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include <zephyr/sys/crc.h>
#include <sprl/debug.h>

#define HDR(buf) ((struct sprl_dump_hdr *)(buf))

void sprl_dump_begin(uint8_t *buf)
{
	memset(buf, 0, sizeof(struct sprl_dump_hdr));
}

void sprl_dump_append(uint8_t *buf, uint32_t cap, const uint8_t *data, size_t n)
{
	struct sprl_dump_hdr *h = HDR(buf);
	uint32_t room = cap - h->len;

	if (n > room) {
		h->flags |= SPRL_DUMP_TRUNCATED;
		n = room;
	}
	memcpy(buf + sizeof(*h) + h->len, data, n);
	h->len += n;
}

void sprl_dump_seal(uint8_t *buf, uint32_t tag_crc32, uint32_t tag_size)
{
	struct sprl_dump_hdr *h = HDR(buf);

	memcpy(h->magic, SPRL_DUMP_MAGIC, sizeof(h->magic));
	h->version = SPRL_DUMP_VERSION;
	h->tag_crc32 = tag_crc32;
	h->tag_size = tag_size;
	h->crc32 = crc32_ieee_update(crc32_ieee(buf, offsetof(struct sprl_dump_hdr, crc32)),
				     buf + sizeof(*h), h->len);
}
