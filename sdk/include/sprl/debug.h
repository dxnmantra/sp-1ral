/*
 * sp-1ral SDK debug kit (CONFIG_SPRL_DEBUG): crash dump format, CONTRACTS.md §8.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SPRL_DEBUG_H_
#define SPRL_DEBUG_H_

#include <stddef.h>
#include <stdint.h>
#include <zephyr/toolchain.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SPRL_DUMP_MAGIC     "SPRLDUMP"
#define SPRL_DUMP_VERSION   1u
#define SPRL_DUMP_TRUNCATED 0x0001u /* flags: the payload was cut at the buffer size */

/* A dump = this header + `len` bytes of Zephyr coredump stream (what the logging backend
 * prints between #CD:BEGIN# and #CD:END#). All integers little-endian.
 */
struct sprl_dump_hdr {
	char magic[8];      /* SPRL_DUMP_MAGIC, no NUL */
	uint16_t version;   /* SPRL_DUMP_VERSION */
	uint16_t flags;     /* SPRL_DUMP_TRUNCATED */
	uint32_t len;       /* payload bytes after the header */
	uint32_t tag_crc32; /* app tag (CONTRACTS §3a) of the image that crashed */
	uint32_t tag_size;
	uint32_t crc32;     /* IEEE CRC-32 over header bytes [0, 24) then the payload */
} __packed;

BUILD_ASSERT(sizeof(struct sprl_dump_hdr) == 28);
BUILD_ASSERT(offsetof(struct sprl_dump_hdr, len) == 12);
BUILD_ASSERT(offsetof(struct sprl_dump_hdr, crc32) == 24);

/* Pure helpers (host-tested). `buf` holds the header, then up to `cap` payload bytes. */
void sprl_dump_begin(uint8_t *buf);
void sprl_dump_append(uint8_t *buf, uint32_t cap, const uint8_t *data, size_t n);
void sprl_dump_seal(uint8_t *buf, uint32_t tag_crc32, uint32_t tag_size);

/* Storage hook (weak): called in fatal-error context with the sealed dump, right before
 * the safety kit reboots. Must not block or allocate. The SDK default stores nothing:
 * on sp1 there is no dump storage until self-write is verified on hardware; it only logs the dump's size and tag.
 */
void sprl_dump_store(const uint8_t *dump, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* SPRL_DEBUG_H_ */
