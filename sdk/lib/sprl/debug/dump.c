/*
 * Coredump backend (CONFIG_DEBUG_COREDUMP_BACKEND_OTHER): the Zephyr coredump stream goes
 * into a RAM buffer behind a struct sprl_dump_hdr (CONTRACTS.md §8), then to the storage
 * hook. Runs in fatal-error context, before the safety kit's reboot.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/debug/coredump.h>
#include <zephyr/logging/log.h>
#include <sprl/abi.h>
#include <sprl/debug.h>

LOG_MODULE_REGISTER(sprl_dump, CONFIG_SPRL_LOG_LEVEL);

BUILD_ASSERT(IS_ENABLED(CONFIG_DEBUG_COREDUMP_BACKEND_OTHER),
	     "CONFIG_SPRL_DEBUG_COREDUMP needs CONFIG_DEBUG_COREDUMP_BACKEND_OTHER");

extern const struct sprl_app_tag sprl_app_tag;

static uint8_t dump_buf[sizeof(struct sprl_dump_hdr) + CONFIG_SPRL_DEBUG_DUMP_SIZE] __aligned(4);

__weak void sprl_dump_store(const uint8_t *dump, size_t len)
{
	const struct sprl_dump_hdr *h = (const struct sprl_dump_hdr *)dump;

	LOG_ERR("crash dump %u B (tag %08x/%u%s) dropped: no dump storage until S2", (unsigned)len,
		h->tag_crc32, h->tag_size, (h->flags & SPRL_DUMP_TRUNCATED) ? ", truncated" : "");
}

static void backend_start(void)
{
	sprl_dump_begin(dump_buf);
}

static void backend_output(uint8_t *buf, size_t buflen)
{
	sprl_dump_append(dump_buf, CONFIG_SPRL_DEBUG_DUMP_SIZE, buf, buflen);
}

static void backend_end(void)
{
	/* Volatile: the tag is sealed after the link, so its initializer (0/0) is not its value. */
	const volatile struct sprl_app_tag *tag = &sprl_app_tag;

	sprl_dump_seal(dump_buf, tag->crc32, tag->image_size);
	sprl_dump_store(dump_buf,
			sizeof(struct sprl_dump_hdr) + ((struct sprl_dump_hdr *)dump_buf)->len);
}

struct coredump_backend_api coredump_backend_other = {
	.start = backend_start,
	.end = backend_end,
	.buffer_output = backend_output,
};
