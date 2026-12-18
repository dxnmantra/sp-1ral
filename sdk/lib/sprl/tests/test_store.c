/*
 * Host test for the app store (sdk/lib/sprl/store.c, CONTRACTS §11) on a fake card. Every
 * write the store makes is checked against an independent model of its window, and the
 * window against the eMMC layout (engine blocks, mod slots, library).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <sprl/emmc.h>
#include <sprl/store.h>

static int fails;
#define CHECK(c)                                                                  \
	do {                                                                      \
		if (!(c)) {                                                       \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);       \
			fails++;                                                  \
		}                                                                 \
	} while (0)

#define CAP   7733248u                          /* SP-1 SEC_COUNT (CONTRACTS §4) */
#define LIB   (CAP - 64u * 2048u)               /* lib_start 7,602,176 */
#define AREA  (LIB - 16u * 2048u)               /* mod area 7,569,408 */
#define SLOT0 (AREA + 2048u)                    /* mod slot 0 */

uint32_t crc32_ieee_update(uint32_t crc, const uint8_t *d, size_t n)
{
	crc = ~crc;
	while (n--) {
		crc ^= *d++;
		for (int k = 0; k < 8; k++) {
			crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1u));
		}
	}
	return ~crc;
}
uint32_t crc32_ieee(const uint8_t *d, size_t n)
{
	return crc32_ieee_update(0, d, n);
}

/* ---- fake card: [AREA, SLOT0) in RAM, everything else reads as 0 ---- */
static uint8_t card[2048][SPRL_EMMC_BLOCK];
static uint32_t cap = CAP, wfirst, wcount, model_win;
static int init_rc, read_fail;
static int64_t now;
static unsigned writes, refused, outside;
static uint32_t lo = UINT32_MAX, hi;

int64_t k_uptime_get(void)
{
	return now;
}

int sprl_emmc_init(uint32_t *blocks)
{
	*blocks = cap;
	return init_rc;
}

int sprl_emmc_read(uint32_t lba, uint8_t *buf, uint32_t n)
{
	if (read_fail) {
		return -EIO;
	}
	for (; n--; lba++, buf += SPRL_EMMC_BLOCK) {
		if (lba >= AREA && lba < SLOT0) {
			memcpy(buf, card[lba - AREA], SPRL_EMMC_BLOCK);
		} else {
			memset(buf, 0, SPRL_EMMC_BLOCK);
		}
	}
	return 0;
}

int sprl_emmc_set_write_windows(const struct sprl_emmc_window *w, uint32_t n)
{
	if (wcount) {
		return -EALREADY;
	}
	CHECK(n == 1); /* the store sets one window */
	wfirst = w[0].first;
	wcount = w[0].count;
	return 0;
}

/* As emmc.c: refused outside the window. Then the independent model: every block in this
 * app's 64-block window, which lies in [AREA + 16, SLOT0).
 */
int sprl_emmc_write(uint32_t lba, const uint8_t *buf, uint32_t n)
{
	if (!sprl_emmc_window_ok(wfirst, wcount, lba, n)) {
		refused++;
		return -EPERM;
	}
	for (uint32_t i = 0; i < n; i++) {
		uint32_t b = lba + i;

		if (b < model_win || b >= model_win + 64u || b < AREA + 16u || b >= SLOT0) {
			outside++;
			continue;
		}
		memcpy(card[b - AREA], buf + i * SPRL_EMMC_BLOCK, SPRL_EMMC_BLOCK);
		lo = b < lo ? b : lo;
		hi = b > hi ? b : hi;
		writes++;
		now++;
	}
	return 0;
}

static void fill(uint8_t *p, size_t n, unsigned seed)
{
	for (size_t i = 0; i < n; i++) {
		p[i] = (uint8_t)(i * 7u + seed);
	}
}

static int saved(const uint8_t *want, size_t n)
{
	static uint8_t got[SPRL_STORE_MAX];

	return sprl_store_load(got, sizeof(got)) == (int)n && !memcmp(got, want, n);
}

static void test_layout(void)
{
	const uint32_t caps[] = {CAP, SPRL_STORE_MIN_CAP + 1u, 0xFFFFFFFFu};
	const uint32_t owners[] = {0, 1, 30, 31, 61, 0x7FFFFFFFu, 0xFFFFFFFFu};

	CHECK(sprl_store_window(0, 0) == 0);
	CHECK(sprl_store_window(SPRL_STORE_MIN_CAP, 0) == 0);
	CHECK(sprl_store_window(CAP, 0) == AREA + 64u);
	CHECK(sprl_store_window(CAP, 30) == SLOT0 - 64u); /* the last window ends at slot 0 */
	for (unsigned c = 0; c < 3; c++) {
		uint32_t a = caps[c] - 64u * 2048u - 16u * 2048u;

		for (uint32_t r = 0; r < 200; r++) {
			uint32_t o = r < 7 ? owners[r] : r * 2654435761u;
			uint32_t w = sprl_store_window(caps[c], o);

			CHECK(w >= a + 64u && w + 64u <= a + 2048u); /* not engine, not mod slots */
			CHECK((w - a) % 64u == 0);
			CHECK(w == a + 64u + (o % 31u) * 64u);
			CHECK(w + 64u <= caps[c] - 64u * 2048u); /* below the library */
		}
	}
}

int main(void)
{
	static uint8_t a[SPRL_STORE_MAX + 1], b[SPRL_STORE_MAX];
	char field[32] = "wakes";
	unsigned w0;

	test_layout();
	model_win = AREA + 64u + (crc32_ieee((uint8_t *)field, 32) % 31u) * 64u;

	/* Before init, and refused inits: nothing set, nothing written. */
	CHECK(sprl_store_load(b, sizeof(b)) == -ENODEV);
	CHECK(sprl_store_save(a, 1, INT64_MAX) == -ENODEV);
	CHECK(sprl_store_init("") == -EINVAL);
	CHECK(sprl_store_init("0123456789abcdef0123456789abcdef") == -EINVAL);
	init_rc = -EIO;
	CHECK(sprl_store_init("wakes") == -EIO);
	init_rc = 0;
	cap = SPRL_STORE_MIN_CAP;
	CHECK(sprl_store_init("wakes") == -ENODEV);
	cap = CAP;
	CHECK(wcount == 0);
	CHECK(sprl_store_load(b, sizeof(b)) == -ENODEV);

	CHECK(sprl_store_init("wakes") == 0);
	CHECK(wfirst == model_win && wcount == 64u); /* the driver window = the app's window */
	CHECK(sprl_store_init("wakes") == -EALREADY);

	/* The driver window at its edges, against a model. */
	for (uint32_t l = model_win - 3u; l < model_win + 67u; l++) {
		for (uint32_t n = 1; n <= 3; n++) {
			CHECK(sprl_emmc_window_ok(wfirst, wcount, l, n) ==
			      (l >= model_win && l + n <= model_win + 64u));
		}
	}

	/* Blank (zeros, then 0xFF): empty. */
	CHECK(sprl_store_load(b, sizeof(b)) == 0);
	memset(card, 0xFF, sizeof(card));
	CHECK(sprl_store_load(b, sizeof(b)) == 0);

	/* Round trips alternate copies. */
	fill(a, 1000, 1);
	CHECK(sprl_store_save(a, 1000, INT64_MAX) == 0);
	CHECK(saved(a, 1000));
	CHECK(lo == model_win && hi == model_win + 2u); /* copy 0: 2 data blocks + header */
	fill(a, 600, 2);
	CHECK(sprl_store_save(a, 600, INT64_MAX) == 0);
	CHECK(saved(a, 600));
	CHECK(hi == model_win + 32u + 2u); /* copy 1 */
	CHECK(sprl_store_save(a, 0, INT64_MAX) == 0);
	CHECK(sprl_store_load(b, sizeof(b)) == 0);

	/* The largest record fills both copies to the window's last block, never past it. */
	fill(a, SPRL_STORE_MAX, 3);
	CHECK(sprl_store_save(a, SPRL_STORE_MAX, INT64_MAX) == 0);
	fill(a, SPRL_STORE_MAX, 4);
	CHECK(sprl_store_save(a, SPRL_STORE_MAX, INT64_MAX) == 0);
	CHECK(saved(a, SPRL_STORE_MAX));
	CHECK(lo == model_win && hi == model_win + 63u);
	w0 = writes;
	CHECK(sprl_store_save(a, SPRL_STORE_MAX + 1u, INT64_MAX) == -EINVAL);
	CHECK(writes == w0);
	CHECK(sprl_store_load(b, 100) == 0); /* record longer than the buffer: empty */

	/* Deadline: no block started at or after it; the previous record stays. */
	fill(b, 3000, 5);
	CHECK(sprl_store_save(b, 3000, INT64_MAX) == 0);
	w0 = writes;
	CHECK(sprl_store_save(a, 3000, now) == -ETIMEDOUT);
	CHECK(writes == w0);
	CHECK(sprl_store_save(a, 3000, now + 3) == -ETIMEDOUT);
	CHECK(writes == w0 + 3u);
	CHECK(saved(b, 3000));
	CHECK(sprl_store_save(a, 3000, now + 7) == 0); /* 6 data blocks + header */
	CHECK(saved(a, 3000));

	/* Corrupt newest data: the older copy. Both: empty. Another owner: empty. */
	{
		uint32_t c0 = model_win - AREA, c1 = c0 + 32u;
		int newest = ((struct sprl_store_hdr *)card[c1])->seq >
			     ((struct sprl_store_hdr *)card[c0])->seq;
		card[(newest ? c1 : c0) + 1][5] ^= 1;
		CHECK(saved(b, 3000));
		card[(newest ? c0 : c1) + 1][5] ^= 1;
		CHECK(sprl_store_load(b, sizeof(b)) == 0);
		card[(newest ? c1 : c0) + 1][5] ^= 1;
		card[(newest ? c0 : c1) + 1][5] ^= 1;
		CHECK(saved(a, 3000));
		for (int c = 0; c < 2; c++) {
			struct sprl_store_hdr *p = (struct sprl_store_hdr *)card[c ? c1 : c0];

			p->owner++;
			p->hdr_crc = crc32_ieee((uint8_t *)p, offsetof(struct sprl_store_hdr, hdr_crc));
		}
		CHECK(sprl_store_load(b, sizeof(b)) == 0);
		((struct sprl_store_hdr *)card[c0])->owner--; /* bad header crc now */
		CHECK(sprl_store_load(b, sizeof(b)) == 0);
	}

	/* A foreign window: the next save still stays in ours. */
	CHECK(sprl_store_save(a, 2000, INT64_MAX) == 0);
	CHECK(saved(a, 2000));

	/* Read errors. */
	read_fail = 1;
	w0 = writes;
	CHECK(sprl_store_load(b, sizeof(b)) == -EIO);
	CHECK(sprl_store_save(a, 10, INT64_MAX) == -EIO);
	CHECK(writes == w0);
	read_fail = 0;

	CHECK(refused == 0 && outside == 0);
	CHECK(lo == model_win && hi == model_win + 63u);
	if (fails) {
		printf("%d failed\n", fails);
		return 1;
	}
	printf("store: ok (%u blocks written, all in [%u, %u))\n", writes, model_win,
	       model_win + 64u);
	return 0;
}
