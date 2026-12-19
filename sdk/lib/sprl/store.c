/*
 * App store (CONFIG_SPRL_STORE, sprl/store.h, CONTRACTS §11). Every write goes through
 * win_write(), which refuses any block outside the app's 64-block window; behind it the
 * driver's write window is that same window, set once in sprl_store_init().
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/crc.h>
#include <sprl/emmc.h>
#include <sprl/store.h>

static uint32_t win; /* first block of this app's window; 0 = no store */
static uint32_t owner;
static uint8_t blk[SPRL_EMMC_BLOCK];

static int win_write(uint32_t b, const uint8_t *buf)
{
	if (!win || !sprl_emmc_window_ok(0, SPRL_STORE_BLOCKS, b, 1)) {
		return -EPERM;
	}
	return sprl_emmc_write(win + b, buf, 1);
}

static uint32_t hdr_crc(const struct sprl_store_hdr *h)
{
	return crc32_ieee((const uint8_t *)h, offsetof(struct sprl_store_hdr, hdr_crc));
}

/* Copy c's header: 1 ours and sane, 0 not, -errno read error. */
static int hdr_read(int c, struct sprl_store_hdr *h)
{
	if (sprl_emmc_read(win + c * SPRL_STORE_COPY, blk, 1)) {
		return -EIO;
	}
	memcpy(h, blk, sizeof(*h));
	return !memcmp(h->magic, SPRL_STORE_MAGIC, 8) && h->owner == owner &&
	       h->len <= SPRL_STORE_MAX && h->hdr_crc == hdr_crc(h);
}

/* Both headers; *newest = the copy with the newer valid header, -1 = none. */
static int scan(struct sprl_store_hdr h[2], int *newest)
{
	int ok[2];

	for (int c = 0; c < 2; c++) {
		ok[c] = hdr_read(c, &h[c]);
		if (ok[c] < 0) {
			return ok[c];
		}
	}
	if (!ok[0] && !ok[1]) {
		*newest = -1;
	} else if (ok[0] != ok[1]) {
		*newest = ok[1];
	} else {
		*newest = (int32_t)(h[1].seq - h[0].seq) > 0;
	}
	return 0;
}

int sprl_store_init(const char *name)
{
	return sprl_store_init_win(name, NULL);
}

int sprl_store_init_win(const char *name, const struct sprl_emmc_window *extra)
{
	char field[32] = {0};
	size_t n = strlen(name);
	uint32_t cap, w;
	int rc;

	if (n == 0 || n >= sizeof(field)) {
		return -EINVAL;
	}
	memcpy(field, name, n);
	rc = sprl_emmc_init(&cap);
	if (rc) {
		return rc;
	}
	owner = crc32_ieee((const uint8_t *)field, sizeof(field));
	w = sprl_store_window(cap, owner);
	if (!w) {
		return -ENODEV;
	}
	struct sprl_emmc_window ws[2] = {{w, SPRL_STORE_BLOCKS}};

	if (extra) {
		ws[1] = *extra;
	}
	rc = sprl_emmc_set_write_windows(ws, extra ? 2u : 1u);
	if (rc) {
		return rc;
	}
	win = w;
	return 0;
}

int sprl_store_load(void *buf, size_t max)
{
	struct sprl_store_hdr h[2];
	int newest, rc;

	if (!win) {
		return -ENODEV;
	}
	rc = scan(h, &newest);
	if (rc) {
		return rc;
	}
	/* Newest first; a copy whose data fails its crc falls back to the other. */
	for (int k = 0; k < 2 && newest >= 0; k++) {
		int c = k ? !newest : newest;
		uint32_t len = h[c].len;
		uint8_t *p = buf;

		if ((k && hdr_read(c, &h[c]) != 1) || len > max) {
			continue;
		}
		for (uint32_t i = 0; i * SPRL_EMMC_BLOCK < len; i++) {
			uint32_t m = MIN(SPRL_EMMC_BLOCK, len - i * SPRL_EMMC_BLOCK);

			if (sprl_emmc_read(win + c * SPRL_STORE_COPY + 1 + i, blk, 1)) {
				return -EIO;
			}
			memcpy(p + i * SPRL_EMMC_BLOCK, blk, m);
		}
		if (crc32_ieee(buf, len) == h[c].crc) {
			return len;
		}
	}
	return 0;
}

int sprl_store_save(const void *buf, size_t len, int64_t deadline)
{
	struct sprl_store_hdr h[2], nh = {0};
	const uint8_t *p = buf;
	int newest, rc, c;

	if (!win) {
		return -ENODEV;
	}
	if (len > SPRL_STORE_MAX) {
		return -EINVAL;
	}
	rc = scan(h, &newest);
	if (rc) {
		return rc;
	}
	c = newest == 0; /* the other copy; copy 0 when there is none */
	for (uint32_t i = 0; i * SPRL_EMMC_BLOCK < len; i++) {
		uint32_t m = MIN(SPRL_EMMC_BLOCK, len - i * SPRL_EMMC_BLOCK);

		if (k_uptime_get() >= deadline) {
			return -ETIMEDOUT;
		}
		memset(blk, 0xFF, sizeof(blk));
		memcpy(blk, p + i * SPRL_EMMC_BLOCK, m);
		rc = win_write(c * SPRL_STORE_COPY + 1 + i, blk);
		if (rc) {
			return rc;
		}
	}
	memcpy(nh.magic, SPRL_STORE_MAGIC, 8);
	nh.owner = owner;
	nh.seq = newest < 0 ? 1 : h[newest].seq + 1;
	nh.len = len;
	nh.crc = crc32_ieee(p, len);
	nh.hdr_crc = hdr_crc(&nh);
	if (k_uptime_get() >= deadline) {
		return -ETIMEDOUT;
	}
	memset(blk, 0, sizeof(blk));
	memcpy(blk, &nh, sizeof(nh));
	return win_write(c * SPRL_STORE_COPY, blk); /* header last */
}
