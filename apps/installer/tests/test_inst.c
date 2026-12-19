/*
 * Host test for apps/installer/src/inst.c (protocol, write guard, COMMIT order), against
 * a fake eMMC. Also proves a slot the installer commits installs with the launcher's
 * lk_install(). Run: apps/installer/tests/run.sh
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sprl/emmc.h>
#include <sprl/store.h>
#include "inst.h"

static int fails, checks;
#define CHECK(c)                                                                          \
	do {                                                                              \
		checks++;                                                                 \
		if (!(c)) {                                                               \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);               \
			fails++;                                                          \
		}                                                                         \
	} while (0)

#define MiB (1024u * 1024u)
#define CAP 7733248u /* measured SEC_COUNT (CONTRACTS §4) */
#define LIB (CAP - LK_LIB_BLOCKS)

/* ---- fake eMMC: the 64 MiB library and the 16 MiB mod area below it are backed; reads
 * elsewhere are 0
 */
#define AREA (LIB - 16 * 2048) /* CONTRACTS §9: engine state, 15 stores, then 15 mod slots */
static uint8_t *lib, *mods, *songs, *stail;
/* sp-1ll (CONTRACTS §12): catalog + reserved + the first 32768 data blocks, and the last
 * 4096 data blocks + the guard are backed; reads in between are 0
 */
#define DEND  (AREA - 8192u)
#define SONGS (16384u + 32768u - 8192u)
#define STAIL (4096u + 8192u)
/* sp-1ll's app-store window (CONTRACTS §11): crc32("sp-1ll" NUL-padded) % 31 = 2 */
#define SP1LL (AREA + 64u + 2u * 64u)

static uint8_t *backing(uint32_t l)
{
	return l >= LIB && l < CAP                 ? lib + (size_t)(l - LIB) * LK_BLOCK
	       : l >= AREA && l < LIB              ? mods + (size_t)(l - AREA) * LK_BLOCK
	       : l >= 8192u && l < 8192u + SONGS   ? songs + (size_t)(l - 8192u) * LK_BLOCK
	       : l >= DEND - 4096u && l < AREA     ? stail + (size_t)(l - (DEND - 4096u)) * LK_BLOCK
						   : NULL;
}
static int writes, write_fail_at = -1, read_fail_at = -1, reads;
static uint32_t log_lba[100000];
/* write #write_fail_at: FAIL = not written, -EIO; LIE = written, -EIO (the card
 * programmed it, the driver timed out); DROP = not written, 0 (silent loss)
 */
enum { FAIL, LIE, DROP };
static int fail_mode = FAIL;

static int f_read(uint32_t lba, uint8_t *b, uint32_t n)
{
	if (reads++ == read_fail_at) {
		return -EIO;
	}
	for (uint32_t i = 0; i < n; i++, b += LK_BLOCK) {
		uint8_t *p = backing(lba + i);

		if (p) {
			memcpy(b, p, LK_BLOCK);
		} else {
			memset(b, 0, LK_BLOCK);
		}
	}
	return 0;
}

static int f_write(uint32_t lba, const uint8_t *b, uint32_t n)
{
	/* independent of inst_write_ok(): library MiB 0..63, mod area MiB 1..15, the backed
	 * song data, the catalog copies' used blocks [8192, 8225), [8256, 8289), sp-1ll's
	 * app-store window
	 */
	bool in = n > 0 && ((lba >= LIB && lba < LIB + 64 * 2048 && n <= LIB + 64 * 2048 - lba) ||
			    (lba >= AREA + 2048 && lba < LIB && n <= LIB - lba) ||
			    (lba >= SP1LL && lba < SP1LL + 64 && n <= SP1LL + 64 - lba) ||
			    (lba >= 16384u && lba < 8192u + SONGS && n <= 8192u + SONGS - lba) ||
			    (lba >= DEND - 4096u && lba < DEND && n <= DEND - lba) ||
			    (lba >= 8192u && lba < 8225u && n <= 8225u - lba) ||
			    (lba >= 8256u && lba < 8289u && n <= 8289u - lba));

	CHECK(in);
	if (!in) {
		return -EIO;
	}
	bool fault = writes == write_fail_at;

	if (!fault || fail_mode == LIE) {
		for (uint32_t i = 0; i < n; i++) {
			log_lba[writes % 100000] = lba + i;
			memcpy(backing(lba + i), b + i * LK_BLOCK, LK_BLOCK);
		}
	}
	writes++;
	return fault && fail_mode != DROP ? -EIO : 0;
}

static const struct inst_io fio = {f_read, f_write, NULL, NULL};
static struct inst st;

/* ---- client side: build a request, feed it byte by byte, decode the response ---- */
static uint8_t enc[INST_OUT_MAX], rsp[INST_OUT_MAX], out[INST_OUT_MAX];
static uint16_t seq;

static void put32(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, 4); /* host is little-endian, like the device */
}

/* returns status; body copied to *body (len *blen) */
static int call(uint8_t cmd, const uint8_t *pl, size_t n, uint8_t **body, size_t *blen)
{
	static uint8_t pkt[INST_REQ_MAX + 64];
	size_t len = 0, e, d;

	pkt[0] = cmd;
	pkt[1] = 0;
	seq++;
	memcpy(pkt + 2, &seq, 2);
	if (n) {
		memcpy(pkt + 4, pl, n);
	}
	put32(pkt + 4 + n, lk_crc32(pkt, 4 + n));
	e = inst_cobs_encode(pkt, n + 8, enc);
	for (size_t i = 0; i < e; i++) {
		CHECK(enc[i] != 0);
		CHECK(inst_rx(&st, enc[i], out) == 0);
	}
	len = inst_rx(&st, 0, out);
	d = inst_cobs_decode(out, len, rsp);
	CHECK(d != SIZE_MAX && d >= 8);
	CHECK(rsp[0] == (cmd | 0x80) && !memcmp(rsp + 2, &seq, 2));
	uint32_t crc;

	memcpy(&crc, rsp + d - 4, 4);
	CHECK(crc == lk_crc32(rsp, d - 4));
	if (body) {
		*body = rsp + 4;
		*blen = d - 8;
	}
	return rsp[1];
}

static int slot_cmd(uint8_t cmd, uint32_t slot)
{
	uint8_t a[4] = {(uint8_t)slot};

	return call(cmd, a, 4, NULL, NULL);
}

static int wr(uint32_t slot, uint32_t off, const uint8_t *d, size_t n)
{
	static uint8_t a[8 + INST_MAX_DATA + 8];

	memset(a, 0, 8);
	a[0] = (uint8_t)slot;
	put32(a + 4, off);
	memcpy(a + 8, d, n);
	return call(INST_WRITE, a, 8 + n, NULL, NULL);
}

static int commit(uint32_t slot, const uint8_t *b0)
{
	uint8_t a[4 + LK_BLOCK] = {(uint8_t)slot};

	memcpy(a + 4, b0, LK_BLOCK);
	return call(INST_COMMIT, a, sizeof(a), NULL, NULL);
}

static bool listed_valid(uint32_t slot)
{
	uint8_t *b;
	size_t n;

	CHECK(call(INST_LIST, NULL, 0, &b, &n) == INST_OK && n == 64 * 257);
	return b[slot * 257] == 1;
}

/* ---- a .sprl file: header + image ---- */
static uint8_t sprl[SPRL_IMG_HDR_SIZE + SPRL_APP_SIZE + LK_BLOCK];

static size_t make_sprl(uint32_t size, uint32_t seed)
{
	struct sprl_image_header h;
	uint8_t *img = sprl + SPRL_IMG_HDR_SIZE;
	uint32_t vec[2] = {0x20010000, SPRL_APP_ADDR + 0x101};

	for (uint32_t i = 0; i < size; i++) {
		img[i] = (uint8_t)(i * seed + (i >> 9));
	}
	memcpy(img, vec, 8);
	if (size > SPRL_TAG_OFF + sizeof(struct sprl_app_tag)) { /* SDK app tag (CONTRACTS §3a) */
		struct sprl_app_tag t = {SPRL_TAG_MAGIC, SPRL_ABI, sizeof(t), size, 0};

		memcpy(img + SPRL_TAG_OFF, &t, sizeof(t));
		t.crc32 = lk_crc32(img, size);
		memcpy(img + SPRL_TAG_OFF, &t, sizeof(t));
	}
	memset(&h, 0, sizeof(h));
	memcpy(h.magic, SPRL_IMG_MAGIC, 8);
	h.abi = SPRL_ABI;
	h.hdr_size = SPRL_IMG_HDR_SIZE;
	h.load_addr = SPRL_APP_ADDR;
	h.image_size = size;
	strcpy(h.name, "test");
	lk_sha256(img, size, h.sha256);
	h.crc32 = lk_crc32(&h, 252);
	memcpy(sprl, &h, sizeof(h));
	memset(img + size, 0xFF, LK_BLOCK); /* block 0 padding for tiny images */
	return SPRL_IMG_HDR_SIZE + size;
}

/* host-tool algorithm: body chunks from file byte 512 at slot offset 512, then COMMIT */
static int push(uint32_t slot, size_t total)
{
	int s = INST_OK;

	for (size_t off = LK_BLOCK; s == INST_OK && off < total; off += INST_MAX_DATA) {
		size_t n = total - off < INST_MAX_DATA ? total - off : INST_MAX_DATA;

		s = wr(slot, (uint32_t)off, sprl + off, n);
	}
	return s ? s : commit(slot, sprl);
}

static void test_cobs(void)
{
	static uint8_t a[2000], e[2100], d[2100];

	for (size_t n = 0; n < 1200; n += (n < 600 ? 1 : 37)) {
		for (int pat = 0; pat < 3; pat++) {
			for (size_t i = 0; i < n; i++) {
				a[i] = pat == 0 ? 0 : pat == 1 ? (uint8_t)(i % 255 + 1)
							       : (uint8_t)(i * 7 % 5);
			}
			size_t el = inst_cobs_encode(a, n, e);

			CHECK(el <= INST_COBS_MAX(n) && memchr(e, 0, el) == NULL);
			CHECK(inst_cobs_decode(e, el, d) == n && !memcmp(a, d, n));
		}
	}
	/* known vectors (Cheshire & Baker / Wikipedia) */
	CHECK(inst_cobs_encode((const uint8_t[]){0}, 1, e) == 2 && e[0] == 1 && e[1] == 1);
	CHECK(inst_cobs_encode((const uint8_t[]){0x11, 0x22, 0, 0x33}, 4, e) == 5 &&
	      !memcmp(e, (const uint8_t[]){3, 0x11, 0x22, 2, 0x33}, 5));
	/* malformed: zero inside, code past the end */
	CHECK(inst_cobs_decode((const uint8_t[]){3, 1, 0}, 3, d) == SIZE_MAX);
	CHECK(inst_cobs_decode((const uint8_t[]){5, 1, 2}, 3, d) == SIZE_MAX);
}

/* inst_rx_bytes: a frame fed in runs answers as fed byte by byte; too long = bad packet */
static void test_rx_bytes(void)
{
	static uint8_t big[INST_COBS_MAX(INST_REQ_MAX) + 10];
	uint8_t pkt[8] = {INST_INFO, 0, 7, 0};
	size_t e, len, d;

	inst_init(&st, &fio, CAP);
	put32(pkt + 4, lk_crc32(pkt, 4));
	e = inst_cobs_encode(pkt, 8, enc);
	inst_rx_bytes(&st, enc, 3);
	inst_rx_bytes(&st, enc + 3, e - 3);
	len = inst_rx(&st, 0, out);
	d = inst_cobs_decode(out, len, rsp);
	CHECK(d == 8 + 32 && rsp[0] == (INST_INFO | 0x80) && rsp[1] == INST_OK && rsp[2] == 7);
	memset(big, 1, sizeof(big));
	inst_rx_bytes(&st, big, sizeof(big) - 20);
	inst_rx_bytes(&st, big, 20); /* past the frame buffer */
	len = inst_rx(&st, 0, out);
	d = inst_cobs_decode(out, len, rsp);
	CHECK(d == 8 && rsp[0] == 0x80 && rsp[1] == INST_E_PACKET);
	len = inst_rx(&st, 0, out); /* and the state is clean again */
	CHECK(len == 0);
}

static void test_guard(void)
{
	const uint32_t lo = LIB, hi = LIB + 64 * 2048;

	CHECK(hi == CAP); /* the whole library, nothing past it */
	CHECK(inst_slot_lba(CAP, 0) == lo && inst_slot_lba(CAP, 63) == hi - 2048);
	CHECK(inst_slot_lba(CAP, 1) == lo + 2048);
	CHECK(inst_write_ok(CAP, lo, 1));               /* lib_start = slot 0 */
	CHECK(inst_write_ok(CAP, lo, 64 * 2048));       /* all 64 slots at once */
	CHECK(inst_write_ok(CAP, hi - 1, 1));
	CHECK(!inst_write_ok(CAP, 0, 1));
	CHECK(!inst_write_ok(CAP, hi - 1, 2));
	CHECK(!inst_write_ok(CAP, CAP, 1));             /* past the card */
	CHECK(!inst_write_ok(CAP, lo, 0));
	CHECK(!inst_write_ok(CAP, lo, 64 * 2048 + 1));
	CHECK(!inst_write_ok(CAP, lo, 0xFFFFFFFFu));    /* wraps */
	CHECK(!inst_write_ok(CAP, 0xFFFFFFFFu, 2));
	CHECK(!inst_write_ok(0, 2048, 1));              /* no card */
	CHECK(!inst_write_ok(2 * LK_LIB_BLOCKS, LK_LIB_BLOCKS, 1)); /* too small */
	CHECK(inst_write_ok(2 * LK_LIB_BLOCKS + 1, LK_LIB_BLOCKS + 1, 1));
	CHECK(inst_write_ok(2 * LK_LIB_BLOCKS + 1, LK_LIB_BLOCKS, 1));   /* mod slot 14 */
	CHECK(!inst_write_ok(2 * LK_LIB_BLOCKS + 1, LK_LIB_BLOCKS, 2));  /* straddles */

	/* the mod slots: [AREA + 2048, LIB), 15 x 1 MiB, never the engine's state/stores */
	const uint32_t mlo = AREA + 2048;

	CHECK(inst_mod_lba(CAP, 0) == mlo && inst_mod_lba(CAP, 14) == LIB - 2048);
	CHECK(AREA == 7569408u); /* CONTRACTS §9 "block 7,569,408 with the SP-1 capacity" */
	CHECK(inst_write_ok(CAP, mlo, 15 * 2048));      /* all 15 mod slots at once */
	CHECK(inst_write_ok(CAP, lo - 1, 1));           /* last block of mod slot 14 */
	CHECK(!inst_write_ok(CAP, lo - 1, 2));          /* across the two windows */
	CHECK(!inst_write_ok(CAP, mlo, 15 * 2048 + 1));
	CHECK(!inst_write_ok(CAP, mlo, 15 * 2048 + 64 * 2048)); /* both windows at once */
	CHECK(!inst_write_ok(CAP, mlo - 1, 1));         /* area MiB 0: state + stores */
	CHECK(!inst_write_ok(CAP, mlo - 1, 2));
	CHECK(!inst_write_ok(CAP, AREA, 1));            /* engine state block */
	CHECK(!inst_write_ok(CAP, AREA + 1, 15));       /* the 15 store blocks */
	CHECK(!inst_write_ok(CAP, AREA - 1, 1));        /* below the area: albums */

	/* The app store (sprl/store.h, CONTRACTS §11): sp-1ll's window (its tuning record) is
	 * writable, whole; every block of the 30 other windows is refused by the guard and by
	 * the installer's driver windows.
	 */
	const char name[32] = "sp-1ll";
	const struct sprl_emmc_window sw = {SP1LL, SPRL_STORE_BLOCKS};

	CHECK(lk_crc32(name, sizeof(name)) == INST_STORE_OWNER && INST_STORE_OWNER % 31 == 2);
	CHECK(inst_store_lba(CAP) == SP1LL && SP1LL == 7569600u);
	CHECK(inst_store_lba(2 * LK_LIB_BLOCKS) == 0);
	CHECK(inst_write_ok(CAP, SP1LL, 64) && !inst_write_ok(CAP, SP1LL, 65));
	CHECK(!inst_write_ok(CAP, SP1LL - 1, 2) && !inst_write_ok(CAP, SP1LL + 63, 2));
	for (uint32_t o = 0; o < SPRL_STORE_WINDOWS; o++) {
		uint32_t w = sprl_store_window(CAP, o);

		CHECK(w >= AREA + 16 && w + SPRL_STORE_BLOCKS <= mlo);
		for (uint32_t b = 0; b < SPRL_STORE_BLOCKS; b++) {
			CHECK(inst_write_ok(CAP, w + b, 1) == (w == SP1LL));
			CHECK(!sprl_emmc_window_ok(mlo, hi - mlo, w + b, 1));
			CHECK(sprl_emmc_window_ok(sw.first, sw.count, w + b, 1) == (w == SP1LL));
		}
	}

	/* Every single block of the card and past it: writable iff it is in a mod slot, the
	 * library, the song data, a used catalog block or sp-1ll's store window (an independent
	 * model with the CONTRACTS numbers, not inst.c's arithmetic).
	 */
	for (uint32_t l = 0; l < CAP + 64; l++) {
		bool want = (l >= AREA + 2048 && l < LIB) || (l >= LIB && l < CAP) ||
			    (l >= 16384u && l < 7561216u) || (l >= 8192u && l < 8225u) ||
			    (l >= 8256u && l < 8289u) || (l >= 7569600u && l < 7569664u);

		if (inst_write_ok(CAP, l, 1) != want) {
			CHECK(0);
			printf("  block %u\n", l);
			break;
		}
	}
	checks++;

	/* The installer's three driver windows (main.c): [mod slot 0, end of card),
	 * [catalog, area - 8192) and sp-1ll's store window. Every block: the driver allows it
	 * iff it is in one of them; never [0, 8192), the guard blocks, the engine state, the
	 * other app-store windows.
	 */
	const struct sprl_emmc_window dw[3] = {{mlo, hi - mlo}, {8192u, DEND - 8192u}, sw};

	CHECK(DEND == sprl_song_data_end(CAP) && DEND == 7561216u);
	for (uint32_t l = 0; l < CAP + 64; l++) {
		bool want = (l >= 8192u && l < 7561216u) || (l >= AREA + 2048 && l < CAP) ||
			    (l >= 7569600u && l < 7569664u);

		if (sprl_emmc_windows_ok(dw, 3, l, 1) != want ||
		    (inst_write_ok(CAP, l, 1) && !want)) {
			CHECK(0);
			printf("  driver block %u\n", l);
			break;
		}
	}
	checks++;
	const uint32_t spts[] = {0, 8191, 8192, 8224, 8225, 8255, 8256, 8288, 8289, 16383, 16384,
				 16385, DEND - 2, DEND - 1, DEND, DEND + 1, AREA - 1, AREA,
				 SP1LL - 1, SP1LL, SP1LL + 31, SP1LL + 32, SP1LL + 63, SP1LL + 64};
	const uint32_t sns[] = {0, 1, 2, 32, 33, 34, 64, 8192, DEND - 16384, DEND - 16383,
				0xFFFFFFFFu};

	for (size_t i = 0; i < sizeof(spts) / 4; i++) {
		for (size_t j = 0; j < sizeof(sns) / 4; j++) {
			uint32_t l = spts[i], n = sns[j];

			CHECK(!inst_write_ok(CAP, l, n) || sprl_emmc_windows_ok(dw, 3, l, n));
		}
	}
	CHECK(inst_write_ok(CAP, 16384, DEND - 16384));       /* all song data at once */
	CHECK(!inst_write_ok(CAP, 16384, DEND - 16383));      /* + 1 guard block */
	CHECK(!inst_write_ok(CAP, 16383, 1));                 /* reserved */
	CHECK(inst_write_ok(CAP, 8192, 33) && !inst_write_ok(CAP, 8192, 34));
	CHECK(inst_write_ok(CAP, 8256, 33) && !inst_write_ok(CAP, 8256, 34));
	CHECK(!inst_write_ok(CAP, 8192, 97));                 /* across both copies */
	CHECK(!inst_write_ok(CAP, DEND - 1, 2));
	CHECK(!inst_write_ok(CAP, DEND, 8192));               /* the guard */
	CHECK(!inst_write_ok(CAP, 0, 8192) && !inst_write_ok(CAP, 8191, 2));
	/* a smaller card moves data end with the area; <= 128 MiB has no region at all */
	CHECK(inst_write_ok(2 * LK_LIB_BLOCKS + 1, 16384, 1));
	CHECK(sprl_song_data_end(2 * LK_LIB_BLOCKS) == 0 && !inst_write_ok(2 * LK_LIB_BLOCKS, 8192, 1));

	/* The driver's write window (sprl/emmc.h) is set by the installer to
	 * [mod slot 0, end of card) = the union of the two adjacent guard windows: every write
	 * the guard allows, the driver allows; the driver allows more only for a write across
	 * lib_start (which the guard refuses), and nothing outside the union.
	 */
	const uint32_t cnt = hi - mlo, pts[] = {0, 1, AREA - 1, AREA, AREA + 1, mlo - 2, mlo - 1,
						mlo, mlo + 1, lo - 2, lo - 1, lo, lo + 1, hi - 2,
						hi - 1, hi, hi + 1, CAP - 1, CAP, 0x7FFFFFFFu,
						0xFFFFFFFEu, 0xFFFFFFFFu};
	const uint32_t ns[] = {0, 1, 2, 8, 2048, 15 * 2048, 64 * 2048, cnt - 1, cnt, cnt + 1,
			       0x80000000u, 0xFFFFFFFFu};

	for (size_t i = 0; i < sizeof(pts) / 4; i++) {
		for (size_t j = 0; j < sizeof(ns) / 4; j++) {
			uint32_t l = pts[i], n = ns[j];
			bool drv = sprl_emmc_window_ok(mlo, cnt, l, n), g = inst_write_ok(CAP, l, n);

			CHECK(!g || drv);
			CHECK(g == drv || (l < lo && n > lo - l)); /* differ only across lib_start */
		}
	}
	CHECK(!sprl_emmc_window_ok(0, 0, 0, 1));                   /* no window: nothing */
	CHECK(!sprl_emmc_window_ok(0xFFFFFFF0u, 0x20, 0xFFFFFFF0u, 1)); /* window wraps */
	CHECK(sprl_emmc_window_ok(0xFFFFFFF0u, 0xF, 0xFFFFFFFEu, 1));
	CHECK(!sprl_emmc_window_ok(0xFFFFFFF0u, 0xF, 0xFFFFFFFEu, 2));
	CHECK(!sprl_emmc_window_ok(10, 5, 14, 0xFFFFFFFFu));         /* n wraps */
	CHECK(sprl_emmc_window_ok(10, 5, 10, 5) && !sprl_emmc_window_ok(10, 5, 9, 1));
}

static void test_protocol(void)
{
	uint8_t *b;
	size_t n;
	uint8_t junk[16] = {0};

	/* no card: INFO answers, the rest says NOCARD */
	inst_init(&st, &fio, 0);
	CHECK(call(INST_INFO, NULL, 0, &b, &n) == INST_OK && n == 32);
	/* u16 fields written in full */
	CHECK(b[0] == (SPRL_ABI & 0xFF) && b[1] == SPRL_ABI >> 8 && b[2] == (INST_PROTO & 0xFF) &&
	      b[3] == INST_PROTO >> 8 && !memcmp(b + 4, "\0\0\0\0", 4));
	CHECK(call(INST_LIST, NULL, 0, NULL, NULL) == INST_E_NOCARD);
	CHECK(slot_cmd(INST_ERASE, 1) == INST_E_NOCARD);
	inst_init(&st, &fio, 2 * LK_LIB_BLOCKS); /* too small = no card */
	CHECK(call(INST_LIST, NULL, 0, NULL, NULL) == INST_E_NOCARD);

	inst_init(&st, &fio, CAP);
	CHECK(call(INST_INFO, NULL, 0, &b, &n) == INST_OK);
	uint32_t cap, ls;

	memcpy(&cap, b + 4, 4);
	memcpy(&ls, b + 8, 4);
	CHECK(cap == CAP && ls == LIB && b[12] == 64 && b[13] == 15 && b[14] == 0 && b[15] == 0x10);
	CHECK(INST_PROTO == 9 && !strcmp(INST_VERSION, "0.10.0"));
	CHECK(!strcmp((const char *)b + 16, INST_VERSION));
	CHECK(call(INST_INFO, junk, 1, NULL, NULL) == INST_E_ARG);
	CHECK(call(0x00, NULL, 0, NULL, NULL) == INST_E_CMD);
	CHECK(call(0x17, NULL, 0, NULL, NULL) == INST_E_CMD); /* first id past JAM_COMMIT */
	CHECK(call(0x7F, NULL, 0, NULL, NULL) == INST_E_CMD);
	CHECK(slot_cmd(INST_ERASE, 64) == INST_E_ARG);
	CHECK(slot_cmd(INST_BOOT, 255) == INST_E_ARG);
	CHECK(call(INST_ERASE, junk, 3, NULL, NULL) == INST_E_ARG);
	CHECK(call(INST_COMMIT, junk, 4, NULL, NULL) == INST_E_ARG);
	CHECK(call(INST_WRITE, junk, 8, NULL, NULL) == INST_E_ARG); /* no data */

	/* bad packets: crc, status byte, too short, undecodable, oversize */
	uint8_t pkt[12] = {INST_INFO, 0, 7, 0};

	put32(pkt + 4, lk_crc32(pkt, 4) ^ 1);
	size_t e = inst_cobs_encode(pkt, 8, enc);

	for (size_t i = 0; i < e; i++) {
		inst_rx(&st, enc[i], out);
	}
	n = inst_cobs_decode(out, inst_rx(&st, 0, out), rsp);
	CHECK(n == 8 && rsp[0] == 0x81 && rsp[1] == INST_E_PACKET && rsp[2] == 7);
	pkt[1] = 1;
	put32(pkt + 4, lk_crc32(pkt, 4));
	e = inst_cobs_encode(pkt, 8, enc);
	for (size_t i = 0; i < e; i++) {
		inst_rx(&st, enc[i], out);
	}
	n = inst_cobs_decode(out, inst_rx(&st, 0, out), rsp);
	CHECK(n == 8 && rsp[1] == INST_E_PACKET);
	inst_rx(&st, 3, out); /* COBS says 2 more bytes, frame ends */
	n = inst_cobs_decode(out, inst_rx(&st, 0, out), rsp);
	CHECK(n == 8 && rsp[0] == 0x80 && rsp[1] == INST_E_PACKET);
	CHECK(inst_rx(&st, 0, out) == 0); /* empty frame: ignored */
	for (int i = 0; i < 20000; i++) {
		CHECK(inst_rx(&st, 0x55, out) == 0);
	}
	n = inst_cobs_decode(out, inst_rx(&st, 0, out), rsp);
	CHECK(n == 8 && rsp[1] == INST_E_PACKET);
	CHECK(call(INST_INFO, NULL, 0, NULL, NULL) == INST_OK); /* recovers */

	/* WRITE argument checks */
	static uint8_t d[INST_MAX_DATA];

	memset(d, 0xA5, sizeof(d));
	CHECK(wr(2, 0, d, 512) == INST_E_ARG);       /* block 0 = header: COMMIT only */
	CHECK(wr(2, 256, d, 512) == INST_E_ARG);     /* unaligned */
	CHECK(wr(2, 513, d, 512) == INST_E_ARG);
	CHECK(wr(2, MiB - 512, d, 512) == INST_OK);  /* last block of the slot */
	CHECK(wr(2, MiB - 512, d, 513) == INST_E_ARG); /* past the slot */
	CHECK(wr(2, MiB, d, 1) == INST_E_ARG);
	CHECK(wr(2, 0xFFFFFE00u, d, 512) == INST_E_ARG);
	CHECK(wr(64, 512, d, 512) == INST_E_ARG);
	CHECK(wr(63, MiB - 512, d, 512) == INST_OK); /* last block of the card */
	CHECK(wr(63, MiB - 512, d, 513) == INST_E_ARG);
	CHECK(wr(2, 512, d, INST_MAX_DATA) == INST_OK);

	/* a short last block is padded with 0xFF, not with what the buffer held before */
	uint8_t *blk1 = lib + (size_t)(inst_slot_lba(CAP, 2) + 2 - LIB) * LK_BLOCK;

	CHECK(wr(2, 1024, d, 100) == INST_OK);
	CHECK(blk1[0] == 0xA5 && blk1[99] == 0xA5 && blk1[100] == 0xFF && blk1[511] == 0xFF);

	/* put() itself refuses: a capacity the guard rejects (but the command checks pass) */
	st.blocks = 2 * LK_LIB_BLOCKS;
	writes = 0;
	CHECK(wr(2, 512, d, 512) == INST_E_GUARD && writes == 0);
	CHECK(slot_cmd(INST_ERASE, 2) == INST_E_GUARD && writes == 0);
	st.blocks = CAP;
}

/* The invariant: a slot with a valid header holds the body that header describes. */
static bool slot_sound(uint32_t slot)
{
	const uint8_t *s = lib + (size_t)(inst_slot_lba(CAP, slot) - LIB) * LK_BLOCK;
	struct sprl_image_header h;
	uint8_t got[32];

	memcpy(&h, s, sizeof(h));
	if (!lk_header_ok(&h)) {
		return true;
	}
	lk_sha256(s + SPRL_IMG_HDR_SIZE, h.image_size, got);
	return !memcmp(got, h.sha256, 32);
}

static int block0_writes(uint32_t slot, int from)
{
	int k = 0;

	for (int i = from; i < writes; i++) {
		k += log_lba[i] == inst_slot_lba(CAP, slot);
	}
	return k;
}

static void test_push(void)
{
	size_t total = make_sprl(70001, 7);
	uint32_t s3 = inst_slot_lba(CAP, 3);
	int w0;

	memset(lib, 0, LK_LIB_BLOCKS * (size_t)LK_BLOCK);
	inst_init(&st, &fio, CAP);
	CHECK(!listed_valid(3));
	writes = 0;
	CHECK(push(3, total) == INST_OK);
	/* order: header invalidated first, body, header (block 0) LAST */
	CHECK(log_lba[0] == s3 && log_lba[writes - 1] == s3);
	w0 = writes;
	CHECK(listed_valid(3));
	for (uint32_t s = 0; s < 64; s++) {
		CHECK(listed_valid(s) == (s == 3));
	}

	/* rewriting a valid slot: its header goes invalid on the first body write */
	CHECK(wr(3, 512, sprl + 512, 512) == INST_OK && !listed_valid(3));
	CHECK(commit(3, sprl) == INST_OK && listed_valid(3));

	/* corrupt body -> SHA, header stays invalid; fixing the body -> OK */
	CHECK(wr(3, 40960, (const uint8_t *)"\x01", 1) == INST_OK);
	CHECK(commit(3, sprl) == INST_E_SHA && !listed_valid(3));
	CHECK(push(3, total) == INST_OK && listed_valid(3));

	/* bad header crc / abi / load_addr -> HEADER, nothing written */
	static uint8_t b0[LK_BLOCK];

	memcpy(b0, sprl, LK_BLOCK);
	b0[60] ^= 1; /* name byte, stale crc */
	writes = 0;
	CHECK(commit(3, b0) == INST_E_HEADER && writes == 0 && listed_valid(3));

	/* Sha right but no valid app tag (none, stale crc, bad magic, tiny image) ->
	 * TAG; block 0 (the header) never written, slot stays invalid
	 */
	for (int k = 0; k < 4; k++) {
		struct sprl_image_header h;
		uint32_t size = k == 3 ? 200 : 70001;
		uint8_t *img = sprl + SPRL_IMG_HDR_SIZE;

		total = make_sprl(size, 7);
		if (k == 0) {
			memset(img + SPRL_TAG_OFF, 0, sizeof(struct sprl_app_tag));
		} else if (k == 1) {
			img[size - 1] ^= 1;
		} else if (k == 2) {
			img[SPRL_TAG_OFF] ^= 1; /* magic; crc field still matches the bytes */
		}
		memcpy(&h, sprl, sizeof(h));
		lk_sha256(img, size, h.sha256);
		h.crc32 = lk_crc32(&h, 252);
		memcpy(sprl, &h, sizeof(h));
		CHECK(slot_cmd(INST_ERASE, 3) == INST_OK);
		w0 = writes;
		CHECK(push(3, total) == INST_E_TAG && !listed_valid(3));
		/* only the invalidating first body write (none: k == 3 fits in block 0) */
		CHECK(block0_writes(3, w0) == (k < 3));
	}
	total = make_sprl(70001, 7);
	CHECK(push(3, total) == INST_OK && listed_valid(3));

	/* ERASE -> invalid; BOOT needs a valid slot */
	CHECK(slot_cmd(INST_ERASE, 3) == INST_OK && !listed_valid(3));
	CHECK(slot_cmd(INST_BOOT, 3) == INST_E_EMPTY && st.reboot == 0);
	CHECK(push(3, total) == INST_OK);
	CHECK(slot_cmd(INST_BOOT, 3) == INST_OK && st.reboot == 0x83);
	CHECK(call(INST_EXIT, NULL, 0, NULL, NULL) == INST_OK && st.exit);

	/* a failed write at every step of a push: the slot is never valid with a wrong body */
	for (int k = 0; k < w0; k++) {
		inst_init(&st, &fio, CAP);
		CHECK(slot_cmd(INST_ERASE, 5) == INST_OK);
		make_sprl(9000 + k * 100, 3); /* body differs from what is on the card */
		total = SPRL_IMG_HDR_SIZE + 9000 + k * 100;
		writes = 0;
		write_fail_at = k;
		int s = push(5, total);

		write_fail_at = -1;
		CHECK(s == INST_E_IO || (s == INST_OK && k >= writes));
		CHECK(listed_valid(5) == (s == INST_OK));
	}
	/* a failed read during COMMIT's hash -> IO, header not written */
	inst_init(&st, &fio, CAP);
	total = make_sprl(70001, 9);
	CHECK(slot_cmd(INST_ERASE, 6) == INST_OK);
	reads = 0;
	read_fail_at = 3;
	CHECK(push(6, total) == INST_E_IO && !listed_valid(6));
	read_fail_at = -1;
	/* tiny image (< 256 bytes): all of it lives in block 0, sha fine, but it can't hold
	 * the app tag at 0x100 -> TAG, header not written
	 */
	total = make_sprl(100, 5);
	CHECK(push(7, total) == INST_E_TAG && !listed_valid(7));
	/* full-size image */
	total = make_sprl(SPRL_APP_SIZE, 11);
	CHECK(push(63, total) == INST_OK && listed_valid(63)); /* last slot, ends at the card's end */
	CHECK(slot_cmd(INST_BOOT, 63) == INST_OK && st.reboot == 0xEF);
	CHECK(push(32, total) == INST_OK && slot_cmd(INST_BOOT, 32) == INST_OK && st.reboot == 0xD0);
	CHECK(push(31, total) == INST_OK && slot_cmd(INST_BOOT, 31) == INST_OK && st.reboot == 0x9F);
	CHECK(push(0, total) == INST_OK && listed_valid(0)); /* first slot, at lib_start */
	CHECK(slot_cmd(INST_BOOT, 0) == INST_OK && st.reboot == 0x80);
}

/* Faults in every mode at every write; the slot never shows a valid header
 * over a body that header doesn't describe, and the next push in the same session works.
 */
static void test_faults(void)
{
	static uint8_t hb[SPRL_IMG_HDR_SIZE];
	size_t total;
	int nw, s, w;

	/* the reviewer's probe: COMMIT's header write lands but reports an I/O error, then a
	 * different image goes to the same slot in the same installer session
	 */
	memset(lib, 0, LK_LIB_BLOCKS * (size_t)LK_BLOCK);
	inst_init(&st, &fio, CAP);
	total = make_sprl(20000, 1);
	writes = 0;
	CHECK(push(5, total) == INST_OK);
	nw = writes;
	CHECK(slot_cmd(INST_ERASE, 5) == INST_OK);
	inst_init(&st, &fio, CAP);
	writes = 0;
	write_fail_at = nw - 1; /* the header */
	fail_mode = LIE;
	CHECK(push(5, total) == INST_E_IO);
	write_fail_at = -1;
	CHECK(listed_valid(5) && slot_sound(5) && st.open_slot == -1); /* landed: image 1 */
	total = make_sprl(20000, 2);
	w = writes;
	CHECK(wr(5, 512, sprl + 512, 4096) == INST_OK);
	CHECK(block0_writes(5, w) == 1 && !listed_valid(5) && slot_sound(5));
	CHECK(push(5, total) == INST_OK && listed_valid(5) && slot_sound(5));

	/* every write of a push of B over a valid A, in every mode, then C interrupted after
	 * its first WRITE, then C in full
	 */
	for (int mode = FAIL; mode <= DROP; mode++) {
		for (int k = 0; k < nw; k++) {
			inst_init(&st, &fio, CAP);
			CHECK(push(5, make_sprl(20000, 3)) == INST_OK);
			total = make_sprl(20000, 4); /* same size: write #nw-1 is the header */
			memcpy(hb, sprl, sizeof(hb));
			writes = 0;
			write_fail_at = k;
			fail_mode = mode;
			s = push(5, total);
			write_fail_at = -1;
			CHECK(s != INST_OK);
			CHECK(slot_sound(5));
			if (listed_valid(5) && mode != LIE) { /* only a dropped invalidate keeps A */
				CHECK(k == 0 && memcmp(lib + (size_t)(inst_slot_lba(CAP, 5) - LIB) *
						       LK_BLOCK, hb, sizeof(hb)) != 0);
			}
			total = make_sprl(30000, 5);
			w = writes;
			CHECK(wr(5, 512, sprl + 512, 4096) == INST_OK);
			CHECK(block0_writes(5, w) <= 1 && !listed_valid(5) && slot_sound(5));
			CHECK(push(5, total) == INST_OK && listed_valid(5) && slot_sound(5));
		}
	}

	/* ERASE failing mid-way, on a valid slot and on an open one (mid re-push) */
	for (int open = 0; open < 2; open++) {
		for (int mode = FAIL; mode <= DROP; mode++) {
			inst_init(&st, &fio, CAP);
			CHECK(push(5, make_sprl(20000, 6)) == INST_OK);
			if (open) {
				make_sprl(20000, 7);
				CHECK(wr(5, 512, sprl + 512, 4096) == INST_OK);
			}
			writes = 0;
			write_fail_at = 0;
			fail_mode = mode;
			s = slot_cmd(INST_ERASE, 5);
			write_fail_at = -1;
			/* a dropped zero block over an already invalid header is still erased */
			CHECK(s == (open && mode == DROP ? INST_OK : INST_E_IO));
			CHECK(slot_sound(5) && st.open_slot == -1);
			total = make_sprl(30000, 8);
			w = writes;
			CHECK(wr(5, 512, sprl + 512, 4096) == INST_OK);
			CHECK(block0_writes(5, w) == 1 && !listed_valid(5) && slot_sound(5));
			CHECK(push(5, total) == INST_OK && listed_valid(5) && slot_sound(5));
		}
	}

	/* ERASE ends the open slot: the WRITE after it invalidates again (CONTRACTS §6) */
	inst_init(&st, &fio, CAP);
	CHECK(wr(9, 512, sprl + 512, 512) == INST_OK);
	w = writes;
	CHECK(slot_cmd(INST_ERASE, 9) == INST_OK && wr(9, 512, sprl + 512, 512) == INST_OK);
	CHECK(block0_writes(9, w) == 2);
	fail_mode = FAIL;
}

/* ---- launcher install from a slot the installer wrote ---- */
static uint8_t fl[MiB];
static uint32_t slot_base;

static const uint8_t *l_map(uint32_t a)
{
	return fl + a;
}

static int l_erase(uint32_t a)
{
	CHECK(lk_flash_range_ok(a, LK_PAGE));
	memset(fl + a, 0xFF, LK_PAGE);
	return 0;
}

static int l_write(uint32_t a, const void *d, uint32_t n)
{
	CHECK(lk_flash_range_ok(a, n));
	for (uint32_t i = 0; i < n; i++) {
		fl[a + i] &= ((const uint8_t *)d)[i];
	}
	return 0;
}

static int l_read(uint32_t lba, uint8_t *b, uint32_t n)
{
	return f_read(slot_base + lba, b, n);
}

static void test_launcher_installs_it(void)
{
	static uint8_t iobuf[LK_IO_BUF];
	const struct lk_io lio = {l_map, l_erase, l_write, l_read, NULL, NULL};
	size_t total = make_sprl(123457, 13);
	uint8_t want[32];

	inst_init(&st, &fio, CAP);
	CHECK(push(4, total) == INST_OK);
	memset(fl, 0xFF, sizeof(fl));
	slot_base = inst_slot_lba(CAP, 4);
	CHECK(lk_install(&lio, 4, 0, iobuf) == 0);
	lk_sha256(fl + SPRL_APP_ADDR, 123457, want);
	CHECK(!memcmp(want, sprl + 24, 32));
	CHECK(lk_app_ok((const struct sprl_lstate *)(fl + SPRL_LSTATE_ADDR), fl + SPRL_APP_ADDR,
			NULL));
}

static uint32_t get32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, 4);
	return v;
}

/* STATUS (0x08): handoff fields + lstate, read only; no card needed; no eMMC access. */
static void test_status(void)
{
	static struct sprl_lstate ls;
	uint8_t *b;
	size_t n;
	uint8_t junk[4] = {0};
	int w = writes, r = reads;

	/* nothing known: no handoff, no lstate, no card */
	inst_init(&st, &fio, 0);
	CHECK(call(INST_STATUS, NULL, 0, &b, &n) == INST_OK && n == INST_STATUS_LEN);
	CHECK(get32(b) == 0 && get32(b + 4) == SPRL_SLOT_UNKNOWN && get32(b + 8) == SPRL_SLOT_UNKNOWN &&
	      get32(b + 12) == 0 && b[16] == 0 && b[17] == 0 && b[18] == 0 && b[19] == 0);
	CHECK(call(INST_STATUS, junk, 4, NULL, NULL) == INST_E_ARG);

	/* valid handoff + sealed lstate */
	inst_init(&st, &fio, CAP);
	memset(&ls, 0, sizeof(ls));
	ls.selected_slot = 5;
	ls.swap_count = 1234;
	lk_lstate_seal(&ls);
	st.lstate = &ls;
	st.handoff_valid = true;
	st.boot_reason = (1u << 1) | (1u << 16); /* DOG + OFF */
	st.image_slot = 5;
	CHECK(call(INST_STATUS, NULL, 0, &b, &n) == INST_OK && n == INST_STATUS_LEN);
	CHECK(get32(b) == 0x10002u && get32(b + 4) == 5 && get32(b + 8) == 5 && get32(b + 12) == 1234 &&
	      b[16] == 1 && b[17] == 1);

	/* a stale handoff copy is not reported; a broken lstate (crc) is reported invalid */
	st.handoff_valid = false;
	ls.swap_count++;
	CHECK(call(INST_STATUS, NULL, 0, &b, &n) == INST_OK);
	CHECK(get32(b) == 0 && get32(b + 4) == SPRL_SLOT_UNKNOWN && get32(b + 8) == SPRL_SLOT_UNKNOWN &&
	      get32(b + 12) == 0 && b[16] == 0 && b[17] == 0);
	/* the handoff block's own shape (same magic, same crc spot) never passes as an lstate */
	struct sprl_handoff h = {.magic = SPRL_HANDOFF_MAGIC, .abi = SPRL_ABI, .size = 64};

	h.crc32 = lk_crc32(&h, 60);
	st.lstate = (const struct sprl_lstate *)&h;
	CHECK(call(INST_STATUS, NULL, 0, &b, &n) == INST_OK && b[16] == 0);
	/* it touched neither the eMMC nor anything else, and opened no slot */
	CHECK(writes == w && reads == r && st.open_slot == -1 && !st.reboot && !st.exit);
}

/* ---- mod slots (proto 3, CONTRACTS §6 MOD_*, §9) ---- */

static uint8_t modf[SPRL_MOD_MAX + LK_BLOCK];

/* A .sprlmod of 96 + body_len bytes; the installer checks the header, not the body's shape. */
static size_t make_mod(uint32_t body_len, uint32_t seed)
{
	struct sprl_mod_hdr h = {.api = SPRL_MOD_API, .hdr_size = SPRL_MOD_HDR_SIZE, .perms = 0xB,
				 .icon = 0x21, .manifest_len = body_len / 2, .body_len = body_len};
	uint8_t *body = modf + SPRL_MOD_HDR_SIZE;

	memcpy(h.magic, SPRL_MOD_MAGIC, 8);
	strcpy(h.name, "piano");
	for (uint32_t i = 0; i < body_len; i++) {
		body[i] = (uint8_t)(i * seed + (i >> 8) + 1);
	}
	lk_sha256(body, body_len, h.sha256);
	h.body_crc = lk_crc32(body, body_len);
	h.hdr_crc = lk_crc32(&h, 92);
	memcpy(modf, &h, sizeof(h));
	memset(body + body_len, 0xFF, LK_BLOCK);
	return SPRL_MOD_HDR_SIZE + body_len;
}

static void reseal_mod(void)
{
	uint32_t c = lk_crc32(modf, 92);

	memcpy(modf + 92, &c, 4);
}

static int mod_wr(uint32_t slot, uint32_t off, const uint8_t *d, size_t n)
{
	static uint8_t a[8 + INST_MAX_DATA];

	memset(a, 0, 8);
	a[0] = (uint8_t)slot;
	put32(a + 4, off);
	memcpy(a + 8, d, n);
	return call(INST_MOD_WRITE, a, 8 + n, NULL, NULL);
}

static int mod_commit(uint32_t slot, const uint8_t *b0)
{
	uint8_t a[4 + LK_BLOCK] = {(uint8_t)slot};

	memcpy(a + 4, b0, LK_BLOCK);
	return call(INST_MOD_COMMIT, a, sizeof(a), NULL, NULL);
}

/* the host tool's algorithm (sprl_install.py mod push) */
static int mod_push(uint32_t slot, size_t total)
{
	int s = INST_OK;

	for (size_t off = LK_BLOCK; s == INST_OK && off < total; off += INST_MAX_DATA) {
		size_t n = total - off < INST_MAX_DATA ? total - off : INST_MAX_DATA;

		s = mod_wr(slot, (uint32_t)off, modf + off, n);
	}
	return s ? s : mod_commit(slot, modf);
}

static bool mod_listed(uint32_t slot, const uint8_t *hdr96)
{
	uint8_t *b;
	size_t n;

	CHECK(call(INST_MOD_LIST, NULL, 0, &b, &n) == INST_OK && n == INST_MOD_LIST_LEN);
	if (hdr96) {
		CHECK(!memcmp(b + slot * 97 + 1, hdr96, SPRL_MOD_HDR_SIZE));
	}
	return b[slot * 97] == 1;
}

static const uint8_t *mod_slot(uint32_t slot)
{
	return mods + (size_t)(inst_mod_lba(CAP, slot) - AREA) * LK_BLOCK;
}

static bool state_blocks_zero(void)
{
	for (size_t i = 0; i < 2048u * LK_BLOCK; i++) {
		if (mods[i]) {
			return false;
		}
	}
	return true;
}

static void test_mods(void)
{
	uint8_t *b;
	size_t n, len;
	uint8_t junk[8] = {0};

	write_fail_at = read_fail_at = -1;
	memset(lib, 0, LK_LIB_BLOCKS * (size_t)LK_BLOCK);
	memset(mods, 0, 16u * MiB);
	inst_init(&st, &fio, 0);
	CHECK(call(INST_MOD_LIST, NULL, 0, NULL, NULL) == INST_E_NOCARD);
	CHECK(slot_cmd(INST_MOD_ERASE, 0) == INST_E_NOCARD);
	inst_init(&st, &fio, CAP);

	/* empty card: 15 records, none valid; argument checks */
	CHECK(call(INST_MOD_LIST, NULL, 0, &b, &n) == INST_OK && n == 15 * 97);
	for (int s = 0; s < 15; s++) {
		CHECK(b[s * 97] == 0);
	}
	int w0 = writes;

	CHECK(call(INST_MOD_LIST, junk, 1, NULL, NULL) == INST_E_ARG);
	CHECK(slot_cmd(INST_MOD_ERASE, 15) == INST_E_ARG);
	CHECK(slot_cmd(INST_MOD_ERASE, 255) == INST_E_ARG);
	CHECK(call(INST_MOD_ERASE, junk, 5, NULL, NULL) == INST_E_ARG);
	CHECK(call(INST_MOD_COMMIT, junk, 4, NULL, NULL) == INST_E_ARG);
	CHECK(call(INST_MOD_WRITE, junk, 8, NULL, NULL) == INST_E_ARG);
	CHECK(mod_wr(15, 512, modf, 1) == INST_E_ARG);
	CHECK(mod_wr(0, 0, modf, 512) == INST_E_ARG);     /* block 0 is MOD_COMMIT's */
	CHECK(mod_wr(0, 100, modf, 1) == INST_E_ARG);     /* not block aligned */
	CHECK(mod_wr(0, SPRL_MOD_MAX, modf, 1) == INST_E_ARG);         /* past a mod file */
	CHECK(mod_wr(0, SPRL_MOD_MAX - 512, modf, 513) == INST_E_ARG); /* runs past it */
	CHECK(writes == w0);
	CHECK(mod_wr(0, SPRL_MOD_MAX - 512, modf, 512) == INST_OK);    /* last block of 32 KiB */
	CHECK(st.open_slot == 64);
	CHECK(slot_cmd(INST_MOD_ERASE, 0) == INST_OK && st.open_slot == -1);

	/* push: a 3-block mod, a sub-block mod (MOD_COMMIT only) and a full 32 KiB one */
	const uint32_t sizes[] = {1200, 300, SPRL_MOD_MAX - SPRL_MOD_HDR_SIZE, 512 - 96, 1};
	const uint32_t slots[] = {3, 0, 14, 7, 1};

	for (int k = 0; k < 5; k++) {
		len = make_mod(sizes[k], 3 + k);
		CHECK(mod_push(slots[k], len) == INST_OK);
		CHECK(mod_listed(slots[k], modf));
		CHECK(!memcmp(mod_slot(slots[k]), modf, len));
		CHECK(st.open_slot == -1);
	}
	CHECK(!mod_listed(2, NULL) && !mod_listed(13, NULL));
	/* a mod slot is not a library slot, and the reverse */
	CHECK(!listed_valid(0) && !listed_valid(3));
	len = make_sprl(5000, 7);
	CHECK(push(4, len) == INST_OK && listed_valid(4) && !mod_listed(4, NULL));
	CHECK(mod_commit(5, sprl) == INST_E_HEADER); /* a .sprl header in a mod slot */
	len = make_mod(1200, 9);
	CHECK(commit(6, modf) == INST_E_HEADER);     /* a .sprlmod header in a library slot */

	/* header checks (the engine's), each with a valid header crc32 */
	struct {
		size_t off;
		uint8_t v;
	} bad[] = {
		{0, 'X'},       /* magic */
		{8, 2},         /* api */
		{10, 95},       /* header size */
		{12, 0x10},     /* permission bit 4 */
		{15, 1},        /* reserved */
		{87, 'x'},      /* name byte 31 */
		{19, 0x7F},     /* manifest length >= body length */
		{23, 0x01},     /* body length > 32,672 */
	};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		make_mod(1200, 9);
		modf[bad[i].off] = bad[i].v;
		reseal_mod();
		CHECK(mod_commit(9, modf) == INST_E_HEADER);
	}
	make_mod(1200, 9);
	modf[92] ^= 1; /* header crc32 */
	CHECK(mod_commit(9, modf) == INST_E_HEADER);

	/* body checks: written body differs (sha256), body crc32 in the header wrong */
	len = make_mod(1200, 9);
	CHECK(mod_push(9, len) == INST_OK && mod_listed(9, modf));
	CHECK(mod_wr(9, 512, modf + 512, 100) == INST_OK && !mod_listed(9, NULL)); /* invalidated */
	modf[600] ^= 0x40;
	CHECK(mod_commit(9, modf) == INST_E_SHA && !mod_listed(9, NULL));
	len = make_mod(1200, 9);
	modf[88] ^= 1; /* body crc32 */
	reseal_mod();
	CHECK(mod_push(9, len) == INST_E_HEADER && !mod_listed(9, NULL));

	/* a read error during the body read-back: nothing written */
	len = make_mod(1200, 9);
	CHECK(mod_push(9, len) == INST_OK);
	int w = writes;

	read_fail_at = reads; /* the first body block read back */
	CHECK(mod_commit(9, modf) == INST_E_IO && writes == w);
	read_fail_at = -1;

	/* erase: block 0 <- zeros, read back; then the slot is empty */
	CHECK(mod_listed(3, NULL));
	CHECK(slot_cmd(INST_MOD_ERASE, 3) == INST_OK && !mod_listed(3, NULL));
	CHECK(mod_slot(3)[0] == 0 && mod_slot(0)[0] == 'S');
	/* a dropped erase is caught by the read-back */
	fail_mode = DROP;
	write_fail_at = writes;
	CHECK(slot_cmd(INST_MOD_ERASE, 0) == INST_E_IO && mod_listed(0, NULL));
	fail_mode = FAIL;
	write_fail_at = -1;

	/* the open slot is shared: a library WRITE closes a mod slot and the reverse */
	len = make_mod(5000, 4);
	CHECK(mod_wr(2, 512, modf + 512, 512) == INST_OK && st.open_slot == 64 + 2);
	CHECK(wr(4, 512, sprl + 512, 512) == INST_OK && st.open_slot == 4 && !listed_valid(4));
	w = writes;
	CHECK(mod_wr(2, 1024, modf + 1024, 512) == INST_OK && writes == w + 2); /* re-invalidated */

	/* nothing ever touched area MiB 0 (the engine's state + store blocks) */
	CHECK(state_blocks_zero());
}

/* ---- sp-1ll song region + catalog (proto 4) ---- */

static int song_write(uint32_t lba, const uint8_t *d, size_t n)
{
	static uint8_t a[4 + INST_SONG_MAX + LK_BLOCK];

	put32(a, lba);
	memcpy(a + 4, d, n);
	return call(INST_SONG_WRITE, a, 4 + n, NULL, NULL);
}

static int song_crc(uint32_t lba, uint32_t nb, uint32_t *crc)
{
	uint8_t a[8], *b;
	size_t n;
	int s;

	put32(a, lba);
	put32(a + 4, nb);
	s = call(INST_SONG_CRC, a, 8, &b, &n);
	if (s == INST_OK) {
		CHECK(n == 4);
		memcpy(crc, b, 4);
	}
	return s;
}

static int region_read(uint32_t lba, uint16_t nb, uint8_t **b, size_t *n)
{
	uint8_t a[6];

	put32(a, lba);
	memcpy(a + 4, &nb, 2);
	return call(INST_REGION_READ, a, 6, b, n);
}

static int cat_write(uint8_t copy, uint32_t off, const uint8_t *d, size_t n)
{
	static uint8_t a[8 + INST_SONG_MAX + LK_BLOCK];

	memset(a, 0, 8);
	a[0] = copy;
	put32(a + 4, off);
	memcpy(a + 8, d, n);
	return call(INST_CAT_WRITE, a, 8 + n, NULL, NULL);
}

static uint8_t ents[SPRL_CAT_MAX * SPRL_CAT_ENTRY];

static void cat_hdr(uint8_t *b0, uint32_t seq, uint16_t count)
{
	struct sprl_cat_hdr h = {.seq = seq, .count = count, .version = SPRL_CAT_VERSION,
				 .data_start = SPRL_SONG_DATA, .data_end = DEND};

	memcpy(h.magic, SPRL_CAT_MAGIC, 8);
	h.entries_crc = lk_crc32(ents, count * SPRL_CAT_ENTRY);
	h.hdr_crc = lk_crc32(&h, offsetof(struct sprl_cat_hdr, hdr_crc));
	memset(b0, 0, LK_BLOCK);
	memcpy(b0, &h, sizeof(h));
}

static int cat_commit(uint8_t copy, const uint8_t *b0)
{
	uint8_t a[4 + LK_BLOCK] = {copy};

	memcpy(a + 4, b0, LK_BLOCK);
	return call(INST_CAT_COMMIT, a, sizeof(a), NULL, NULL);
}

struct sinfo {
	uint32_t seq, end;
	uint16_t count;
	uint8_t active;
};

static struct sinfo song_info(void)
{
	struct sinfo s = {0};
	uint8_t *b;
	size_t n;

	CHECK(call(INST_SONG_INFO, NULL, 0, &b, &n) == INST_OK && n == INST_SONG_INFO_LEN);
	CHECK(get32(b) == 8192u && get32(b + 4) == 16384u && get32(b + 20) == INST_SONG_MAX);
	CHECK(b[19] == 0);
	s.end = get32(b + 8);
	s.seq = get32(b + 12);
	memcpy(&s.count, b + 16, 2);
	s.active = b[18];
	return s;
}

/* entries for `count` songs of `len` blocks from block 16384 + 16-aligned */
static void make_ents(uint16_t count, uint32_t len)
{
	memset(ents, 0, sizeof(ents));
	for (uint32_t i = 0; i < count; i++) {
		struct sprl_cat_entry e = {.start = 16384u + i * ((len + 15) & ~15u), .len = len,
					   .uid = 0x1000 + i};

		memcpy(ents + i * SPRL_CAT_ENTRY, &e, sizeof(e));
	}
}

/* one full catalog update to the inactive copy: entries, then header */
static int cat_update(uint8_t copy, uint32_t seq, uint16_t count)
{
	uint32_t nb = (count * SPRL_CAT_ENTRY + LK_BLOCK - 1) / LK_BLOCK;
	uint8_t b0[LK_BLOCK];
	int s = INST_OK;

	for (uint32_t o = 0; o < nb && s == INST_OK; o += 32) {
		uint32_t k = nb - o < 32 ? nb - o : 32;

		s = cat_write(copy, 1 + o, ents + o * LK_BLOCK, k * LK_BLOCK);
	}
	cat_hdr(b0, seq, count);
	return s ? s : cat_commit(copy, b0);
}

static void test_songs(void)
{
	static uint8_t d[INST_SONG_MAX + LK_BLOCK];
	uint8_t *b, b0[LK_BLOCK];
	size_t n;
	uint32_t crc;
	struct sinfo si;

	memset(songs, 0, (size_t)SONGS * LK_BLOCK);
	memset(stail, 0, (size_t)STAIL * LK_BLOCK);
	inst_init(&st, &fio, 0);
	CHECK(call(INST_SONG_INFO, NULL, 0, NULL, NULL) == INST_E_NOCARD);
	CHECK(song_write(16384, d, 512) == INST_E_NOCARD);
	inst_init(&st, &fio, CAP);

	/* empty card: no catalog copy */
	si = song_info();
	CHECK(si.end == DEND && si.seq == 0 && si.count == 0 && si.active == 0xFF);
	CHECK(call(INST_SONG_INFO, d, 1, NULL, NULL) == INST_E_ARG);

	/* SONG_WRITE: whole blocks, 1..32, inside [16384, data end) only */
	for (size_t i = 0; i < sizeof(d); i++) {
		d[i] = (uint8_t)(i * 7 + 3);
	}
	int w0 = writes;

	CHECK(song_write(16384, d, INST_SONG_MAX) == INST_OK);
	CHECK(!memcmp(backing(16384), d, INST_SONG_MAX));
	CHECK(song_write(DEND - 32, d, INST_SONG_MAX) == INST_OK); /* last 32 data blocks */
	CHECK(!memcmp(backing(DEND - 1), d + 31 * LK_BLOCK, LK_BLOCK));
	CHECK(song_write(DEND - 31, d, INST_SONG_MAX) == INST_E_GUARD); /* 1 into the guard */
	CHECK(song_write(DEND, d, 512) == INST_E_GUARD);
	CHECK(song_write(16383, d, 1024) == INST_E_GUARD);     /* 1 into reserved */
	CHECK(song_write(8192, d, 512) == INST_E_GUARD);       /* catalog: CAT_* only */
	CHECK(song_write(0, d, 512) == INST_E_GUARD);
	CHECK(song_write(AREA, d, 512) == INST_E_GUARD);
	CHECK(song_write(LIB, d, 512) == INST_E_GUARD);        /* library: WRITE only */
	CHECK(song_write(0xFFFFFFF0u, d, INST_SONG_MAX) == INST_E_GUARD); /* wraps */
	CHECK(song_write(16384, d, 511) == INST_E_ARG);
	CHECK(song_write(16384, d, 513) == INST_E_ARG);
	CHECK(call(INST_SONG_WRITE, d, 4, NULL, NULL) == INST_E_ARG); /* no data */
	CHECK(writes == w0 + 2);                                      /* refused = not written */

	/* SONG_CRC = zlib crc32 of the blocks; reads over [8192, data end), 1..4096 blocks */
	CHECK(song_crc(16384, 32, &crc) == INST_OK && crc == lk_crc32(d, INST_SONG_MAX));
	CHECK(song_crc(16384, 33, &crc) == INST_OK &&
	      crc == lk_crc32_update(lk_crc32(d, INST_SONG_MAX), backing(16384 + 32), LK_BLOCK));
	CHECK(song_crc(16384, 4096, &crc) == INST_OK);
	CHECK(song_crc(16384, 4097, &crc) == INST_E_ARG);
	CHECK(song_crc(16384, 0, &crc) == INST_E_ARG);
	CHECK(song_crc(DEND - 1, 1, &crc) == INST_OK && song_crc(DEND - 1, 2, &crc) == INST_E_ARG);
	CHECK(song_crc(8192, 1, &crc) == INST_OK && song_crc(8191, 1, &crc) == INST_E_ARG);
	CHECK(call(INST_SONG_CRC, d, 7, NULL, NULL) == INST_E_ARG);
	read_fail_at = reads;
	CHECK(song_crc(16384, 64, &crc) == INST_E_IO);
	read_fail_at = -1;

	/* REGION_READ: 1..32 blocks over [8192, data end) */
	CHECK(region_read(16384, 32, &b, &n) == INST_OK && n == INST_SONG_MAX &&
	      !memcmp(b, d, INST_SONG_MAX));
	CHECK(region_read(16384, 33, &b, &n) == INST_E_ARG);
	CHECK(region_read(16384, 0, &b, &n) == INST_E_ARG);
	CHECK(region_read(8191, 1, &b, &n) == INST_E_ARG);
	CHECK(region_read(DEND - 1, 2, &b, &n) == INST_E_ARG);
	CHECK(region_read(AREA, 1, &b, &n) == INST_E_ARG);     /* no reads of the mod area */
	CHECK(call(INST_REGION_READ, d, 8, NULL, NULL) == INST_E_ARG);

	/* first catalog: copy 0 (no active copy), seq free */
	make_ents(3, 40);
	CHECK(cat_write(1, 1, ents, LK_BLOCK) == INST_E_GUARD); /* not the inactive copy */
	CHECK(cat_write(2, 1, ents, LK_BLOCK) == INST_E_ARG);
	CHECK(cat_write(0, 0, ents, LK_BLOCK) == INST_E_ARG);   /* header: CAT_COMMIT only */
	CHECK(cat_write(0, 32, ents, 1024) == INST_E_ARG);      /* past block 32 */
	CHECK(cat_write(0, 32, ents, 512) == INST_OK);
	CHECK(cat_write(0, 1, ents, 100) == INST_E_ARG);
	CHECK(call(INST_CAT_WRITE, d, 8, NULL, NULL) == INST_E_ARG);
	CHECK(cat_update(0, 7, 3) == INST_OK);
	si = song_info();
	CHECK(si.active == 0 && si.seq == 7 && si.count == 3);

	/* next update goes to copy 1 with seq 8; copy 0 refused while active */
	make_ents(5, 100);
	CHECK(cat_write(0, 1, ents, LK_BLOCK) == INST_E_GUARD);
	cat_hdr(b0, 8, 5);
	CHECK(cat_commit(0, b0) == INST_E_GUARD);
	CHECK(cat_update(1, 9, 5) == INST_E_HEADER);            /* seq must be active + 1 */
	CHECK(cat_update(1, 7, 5) == INST_E_HEADER);
	si = song_info();
	CHECK(si.active == 0 && si.seq == 7 && si.count == 3);  /* refused = old one stays */

	/* header checks */
	struct sprl_cat_hdr h;

	cat_hdr(b0, 8, 5);
	memcpy(&h, b0, sizeof(h));
	b0[0] ^= 1; /* magic (crc now also wrong) */
	CHECK(cat_commit(1, b0) == INST_E_HEADER);
	cat_hdr(b0, 8, 5);
	b0[offsetof(struct sprl_cat_hdr, hdr_crc)] ^= 1;
	CHECK(cat_commit(1, b0) == INST_E_HEADER);
	cat_hdr(b0, 8, 5);
	b0[offsetof(struct sprl_cat_hdr, entries_crc)] ^= 1; /* hdr crc re-sealed below */
	memcpy(&h, b0, sizeof(h));
	h.hdr_crc = lk_crc32(&h, offsetof(struct sprl_cat_hdr, hdr_crc));
	memcpy(b0, &h, sizeof(h));
	CHECK(cat_commit(1, b0) == INST_E_HEADER);            /* entries crc vs the card */
	h.entries_crc = lk_crc32(ents, 5 * SPRL_CAT_ENTRY);
	h.data_end = DEND + 1;
	h.hdr_crc = lk_crc32(&h, offsetof(struct sprl_cat_hdr, hdr_crc));
	memcpy(b0, &h, sizeof(h));
	CHECK(cat_commit(1, b0) == INST_E_HEADER);            /* another card's bounds */
	h.data_end = DEND;
	h.count = SPRL_CAT_MAX + 1;
	h.hdr_crc = lk_crc32(&h, offsetof(struct sprl_cat_hdr, hdr_crc));
	memcpy(b0, &h, sizeof(h));
	CHECK(cat_commit(1, b0) == INST_E_HEADER);
	CHECK(call(INST_CAT_COMMIT, b0, 100, NULL, NULL) == INST_E_ARG);

	/* an entry outside the data range is refused (entries written, crc right) */
	struct sprl_cat_entry e;
	const uint32_t bad[][2] = {{16383, 1}, {DEND - 1, 2}, {16384, 0}, {DEND, 1},
				   {0xFFFFFFF0u, 0x20}, {LIB, 1}};

	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		make_ents(5, 100);
		memcpy(&e, ents + 4 * SPRL_CAT_ENTRY, sizeof(e));
		e.start = bad[i][0];
		e.len = bad[i][1];
		memcpy(ents + 4 * SPRL_CAT_ENTRY, &e, sizeof(e));
		CHECK(cat_update(1, 8, 5) == INST_E_HEADER);
	}
	si = song_info();
	CHECK(si.active == 0 && si.seq == 7 && si.count == 3);

	/* torn commit: entries written, the header write fails / is lost / programmed but
	 * reported failed: the previous catalog stays (or the new one is whole)
	 */
	make_ents(5, 100);
	write_fail_at = writes + 1; /* entries = write #0, header = write #1 */
	fail_mode = FAIL;
	CHECK(cat_update(1, 8, 5) == INST_E_IO);
	si = song_info();
	CHECK(si.active == 0 && si.seq == 7 && si.count == 3);
	write_fail_at = writes + 1;
	fail_mode = DROP; /* silent loss: the read-back catches it */
	CHECK(cat_update(1, 8, 5) == INST_E_IO);
	si = song_info();
	CHECK(si.active == 0 && si.seq == 7 && si.count == 3);
	write_fail_at = writes + 1;
	fail_mode = LIE;  /* the card has it: the new catalog, whole */
	CHECK(cat_update(1, 8, 5) == INST_E_IO);
	write_fail_at = -1;
	fail_mode = FAIL;
	si = song_info();
	CHECK(si.active == 1 && si.seq == 8 && si.count == 5);
	/* a half-written entries area in the now inactive copy 0 never wins */
	make_ents(200, 16);
	CHECK(cat_write(0, 1, ents, 16 * LK_BLOCK) == INST_OK);
	si = song_info();
	CHECK(si.active == 1 && si.seq == 8 && si.count == 5);
	/* a torn header block (half old, half new) fails its crc */
	cat_hdr(b0, 9, 200);
	memcpy(backing(8192), b0, 16);
	si = song_info();
	CHECK(si.active == 1 && si.seq == 8);
	CHECK(cat_update(0, 9, 200) == INST_OK); /* 25 entry blocks */
	si = song_info();
	CHECK(si.active == 0 && si.seq == 9 && si.count == 200);

	/* 256 entries = 32 entry blocks, two CAT_WRITEs; seq wraps */
	make_ents(256, 16);
	CHECK(cat_update(1, 10, 256) == INST_OK);
	si = song_info();
	CHECK(si.active == 1 && si.count == 256);
	memset(songs, 0, (size_t)(16384 - 8192) * LK_BLOCK);
	make_ents(1, 16);
	CHECK(cat_update(0, 0xFFFFFFFFu, 1) == INST_OK);       /* no active copy: any seq */
	CHECK(cat_update(1, 0, 1) == INST_OK);                 /* wraps to 0: newer */
	si = song_info();
	CHECK(si.active == 1 && si.seq == 0);
	CHECK(cat_update(0, 1, 0) == INST_OK);                 /* empty catalog is valid */
	si = song_info();
	CHECK(si.active == 0 && si.seq == 1 && si.count == 0);

	/* a failed read while choosing the copy is an I/O error, nothing written */
	w0 = writes;
	read_fail_at = reads;
	CHECK(cat_write(1, 1, ents, LK_BLOCK) == INST_E_IO);
	read_fail_at = -1;
	CHECK(writes == w0);

	/* nothing outside the song region + catalog was written by any of it */
	CHECK(state_blocks_zero());
}

/* ---- sp-1ll's jam pool (proto 9, CONTRACTS §12.5) ---- */

#define POOL 32768u /* the pool extent, inside the backed song data */
#define PLEN 1024u
static uint8_t idx[256 * 64], jam[64 * LK_BLOCK], nh[LK_BLOCK], snap[PLEN * LK_BLOCK];
static uint32_t pseq, pwp, pc, pnext, jlen; /* the pool as on the card */
static uint8_t pact;

static uint8_t *pool_blk(uint32_t b)
{
	return backing(POOL + b);
}

static uint16_t t_crc16(const uint8_t *p, uint32_t n) /* CRC-16/CCITT-FALSE */
{
	uint16_t c = 0xFFFF;

	while (n--) {
		c ^= (uint16_t)(*p++ << 8);
		for (int k = 0; k < 8; k++) {
			c = c & 0x8000 ? (uint16_t)(c << 1 ^ 0x1021) : (uint16_t)(c << 1);
		}
	}
	return c;
}

static void pool_hdr(uint8_t *b, uint32_t sq, uint32_t wp, uint32_t count, uint32_t next,
		     uint8_t act, uint32_t icrc)
{
	memset(b, 0, LK_BLOCK);
	memcpy(b, "SP1LJPL1", 8);
	put32(b + 8, sq);
	put32(b + 12, wp);
	put32(b + 16, count);
	put32(b + 20, next);
	b[24] = act;
	put32(b + 28, icrc);
	put32(b + 508, lk_crc32(b, 508));
}

/* jam pnext: header, start state, nev event blocks each followed by `audio` audio blocks; its
 * index entry at idx[pc]; nh = the successor header
 */
static void prep(uint32_t nev, uint32_t audio)
{
	uint32_t p = 2;

	memset(jam, 0, sizeof(jam));
	memcpy(jam, "SP1LJAM1", 8);
	put32(jam + 12, pnext);
	put32(jam + 508, lk_crc32(jam, 508));
	memset(jam + LK_BLOCK, 0x5A, LK_BLOCK);
	for (uint32_t k = 0; k < nev; k++, p += 1 + audio) {
		uint8_t *b = jam + p * LK_BLOCK;
		uint16_t used = (uint16_t)(100 + k), c;

		memset(b + 8, (int)(k + pnext), used);
		b[0] = (uint8_t)pnext;
		b[1] = (uint8_t)(pnext >> 8);
		b[2] = (uint8_t)k;
		b[3] = (uint8_t)(k >> 8);
		b[6] = (uint8_t)used;
		b[7] = (uint8_t)((used | audio << 9) >> 8);
		c = t_crc16(b + 8, 504);
		b[4] = (uint8_t)c;
		b[5] = (uint8_t)(c >> 8);
		memset(b + LK_BLOCK, 0xA5, audio * LK_BLOCK);
	}
	jlen = p;
	memset(idx + pc * 64, 0, sizeof(idx) - pc * 64);
	put32(idx + pc * 64, pnext);
	put32(idx + pc * 64 + 4, pwp);
	put32(idx + pc * 64 + 8, jlen);
	pool_hdr(nh, pseq + 1, pwp + jlen, pc + 1, pnext + 1, (uint8_t)(1 - pact),
		 lk_crc32(idx, (pc + 1) * 64));
}

/* the studio's send-back: the jam at pool block `at`, the index copy, then JAM_COMMIT */
static int jam_send(uint8_t copy, uint32_t at)
{
	uint8_t a[4 + LK_BLOCK] = {copy};
	uint32_t nb = ((pc + 1) * 64 + LK_BLOCK - 1) / LK_BLOCK;

	CHECK(song_write(POOL + at, jam, jlen * LK_BLOCK) == INST_OK);
	CHECK(song_write(POOL + 2 + 32 * (1u - pact), idx, nb * LK_BLOCK) == INST_OK);
	memcpy(a + 4, nh, LK_BLOCK);
	return call(INST_JAM_COMMIT, a, sizeof(a), NULL, NULL);
}

/* header copies + every committed jam, as they were before a refused commit */
static void take_snap(void)
{
	memcpy(snap, pool_blk(0), 2 * LK_BLOCK);
	memcpy(snap + 66 * LK_BLOCK, pool_blk(66), (pwp - 66) * LK_BLOCK);
}

static bool snap_same(void)
{
	return !memcmp(snap, pool_blk(0), 2 * LK_BLOCK) &&
	       !memcmp(snap + 66 * LK_BLOCK, pool_blk(66), (pwp - 66) * LK_BLOCK);
}

static void refused(uint8_t copy, uint32_t at, int want)
{
	int w0 = writes, s = jam_send(copy, at);

	CHECK(s == want);
	CHECK(writes == w0 + 2); /* the two SONG_WRITEs only */
	CHECK(snap_same());
}

static void committed(void)
{
	uint8_t *b;
	size_t n;
	int w0 = writes;

	CHECK(jam_send((uint8_t)(1 - pact), pwp) == INST_OK);
	CHECK(writes == w0 + 3 && log_lba[(writes - 1) % 100000] == POOL + ((pseq + 1) & 1));
	CHECK(!memcmp(pool_blk((pseq + 1) & 1), nh, LK_BLOCK));
	pseq++;
	pact = (uint8_t)(1 - pact);
	/* read back: the header, the new index entry, the jam at the old write pointer */
	CHECK(region_read(POOL + (pseq & 1), 1, &b, &n) == INST_OK && !memcmp(b, nh, LK_BLOCK));
	CHECK(region_read(POOL + 2 + 32 * pact + pc / 8, 1, &b, &n) == INST_OK &&
	      get32(b + pc % 8 * 64) == pnext && get32(b + pc % 8 * 64 + 4) == pwp);
	CHECK(region_read(POOL + pwp, 1, &b, &n) == INST_OK && !memcmp(b, "SP1LJAM1", 8) &&
	      get32(b + 12) == pnext);
	pwp += jlen;
	pc++;
	pnext++;
}

static void test_jams(void)
{
	struct sinfo si = song_info();
	uint8_t copy = si.active == 0 ? 1 : 0, a[4 + LK_BLOCK] = {0};

	/* a catalog without a pool: refused */
	make_ents(1, 16);
	CHECK(cat_update(copy, si.seq + 1, 1) == INST_OK);
	CHECK(call(INST_JAM_COMMIT, a, sizeof(a), NULL, NULL) == INST_E_GUARD);
	CHECK(call(INST_JAM_COMMIT, a, 4, NULL, NULL) == INST_E_ARG);

	/* the pool entry, formatted as sp-1ll does: seq 1 at block 1, wp 66, next 1 */
	struct sprl_cat_entry e = {.start = POOL, .len = PLEN, .flags = SPRL_CAT_F_JAM};

	memcpy(ents + SPRL_CAT_ENTRY, &e, sizeof(e));
	CHECK(cat_update((uint8_t)(1 - copy), si.seq + 2, 2) == INST_OK);
	memset(pool_blk(0), 0, PLEN * LK_BLOCK);
	pseq = 1, pwp = 66, pc = 0, pnext = 1, pact = 0;
	pool_hdr(pool_blk(1), pseq, pwp, pc, pnext, pact, 0);

	prep(3, 0);
	committed(); /* seq 2 at block 0 */
	prep(2, 2);
	committed(); /* seq 3 at block 1, a jam with master audio */
	CHECK(pseq == 3 && pc == 2 && pwp == 66 + 5 + 8);

	take_snap();
	prep(2, 1); /* a jam written elsewhere than the free tail */
	put32(idx + pc * 64 + 4, pwp + 4);
	pool_hdr(nh, pseq + 1, pwp + 4 + jlen, pc + 1, pnext + 1, (uint8_t)(1 - pact),
		 lk_crc32(idx, (pc + 1) * 64));
	refused((uint8_t)(1 - pact), pwp + 4, INST_E_GUARD);
	prep(2, 1); /* the new write pointer past the pool */
	put32(idx + pc * 64 + 8, PLEN + 1 - pwp);
	pool_hdr(nh, pseq + 1, PLEN + 1, pc + 1, pnext + 1, (uint8_t)(1 - pact),
		 lk_crc32(idx, (pc + 1) * 64));
	refused((uint8_t)(1 - pact), pwp, INST_E_GUARD);
	prep(2, 1); /* bad jam header crc */
	jam[508] ^= 1;
	refused((uint8_t)(1 - pact), pwp, INST_E_HEADER);
	prep(2, 1); /* bad event-block crc16 */
	jam[4 * LK_BLOCK + 4] ^= 1; /* the second event block (block 3 = audio) */
	refused((uint8_t)(1 - pact), pwp, INST_E_HEADER);
	prep(2, 1); /* event block seq out of order */
	jam[2 * LK_BLOCK + 2] = 1;
	refused((uint8_t)(1 - pact), pwp, INST_E_HEADER);
	prep(2, 2); /* the walk runs past the entry's end (its last audio cut) */
	put32(idx + pc * 64 + 8, jlen - 1);
	pool_hdr(nh, pseq + 1, pwp + jlen - 1, pc + 1, pnext + 1, (uint8_t)(1 - pact),
		 lk_crc32(idx, (pc + 1) * 64));
	refused((uint8_t)(1 - pact), pwp, INST_E_HEADER);
	prep(2, 1); /* wrong header seq */
	pool_hdr(nh, pseq + 2, pwp + jlen, pc + 1, pnext + 1, (uint8_t)(1 - pact),
		 lk_crc32(idx, (pc + 1) * 64));
	refused((uint8_t)(1 - pact), pwp, INST_E_HEADER);
	prep(2, 1); /* an old index entry changed (its crc right) */
	idx[20] ^= 1;
	pool_hdr(nh, pseq + 1, pwp + jlen, pc + 1, pnext + 1, (uint8_t)(1 - pact),
		 lk_crc32(idx, (pc + 1) * 64));
	refused((uint8_t)(1 - pact), pwp, INST_E_HEADER);
	idx[20] ^= 1;
	prep(2, 1); /* bad index crc */
	pool_hdr(nh, pseq + 1, pwp + jlen, pc + 1, pnext + 1, (uint8_t)(1 - pact),
		 lk_crc32(idx, (pc + 1) * 64) ^ 1);
	refused((uint8_t)(1 - pact), pwp, INST_E_HEADER);
	prep(2, 1); /* bad header crc */
	nh[100] ^= 1;
	refused((uint8_t)(1 - pact), pwp, INST_E_HEADER);
	prep(2, 1); /* wrong copy byte: the active index copy, then no copy at all */
	refused(pact, pwp, INST_E_GUARD);
	refused(2, pwp, INST_E_ARG);

	/* still a good pool: the next jam goes in */
	prep(4, 0);
	committed();
	CHECK(pseq == 4 && pc == 3 && pnext == 4);
	CHECK(state_blocks_zero());
}

/* ---- sp-1ll's app-store window (proto 5) ---- */

static int store_read(uint32_t off, uint16_t nb, uint8_t **b, size_t *n)
{
	uint8_t a[6];

	put32(a, off);
	memcpy(a + 4, &nb, 2);
	return call(INST_STORE_READ, a, 6, b, n);
}

static int store_write(uint32_t off, const uint8_t *d, size_t n)
{
	static uint8_t a[4 + INST_SONG_MAX + LK_BLOCK];

	put32(a, off);
	memcpy(a + 4, d, n);
	return call(INST_STORE_WRITE, a, 4 + n, NULL, NULL);
}

static void test_store(void)
{
	static uint8_t d[INST_SONG_MAX + LK_BLOCK];
	uint8_t *b;
	size_t n;
	int w0;

	for (size_t i = 0; i < sizeof(d); i++) {
		d[i] = (uint8_t)(i * 13 + 5);
	}
	inst_init(&st, &fio, 0);
	CHECK(store_read(0, 1, &b, &n) == INST_E_NOCARD);
	CHECK(store_write(0, d, 512) == INST_E_NOCARD);
	inst_init(&st, &fio, CAP);

	/* STORE_WRITE: 1..32 whole blocks at offset 0..63, offset + n <= 64; lands at w + off */
	w0 = writes;
	CHECK(store_write(0, d, 512) == INST_OK && !memcmp(backing(SP1LL), d, 512));
	CHECK(store_write(1, d, INST_SONG_MAX) == INST_OK &&
	      !memcmp(backing(SP1LL + 1), d, INST_SONG_MAX));
	CHECK(store_write(32, d, INST_SONG_MAX) == INST_OK &&
	      !memcmp(backing(SP1LL + 32), d, INST_SONG_MAX));
	CHECK(store_write(63, d + 512, 512) == INST_OK && !memcmp(backing(SP1LL + 63), d + 512, 512));
	CHECK(log_lba[(writes - 1) % 100000] == SP1LL + 63);
	CHECK(writes == w0 + 4);
	CHECK(store_write(64, d, 512) == INST_E_ARG);            /* past the window */
	CHECK(store_write(63, d, 1024) == INST_E_ARG);           /* straddles 64 */
	CHECK(store_write(33, d, INST_SONG_MAX) == INST_E_ARG);
	CHECK(store_write(0xFFFFFFFFu, d, 512) == INST_E_ARG);
	CHECK(store_write(0, d, 511) == INST_E_ARG);             /* whole blocks only */
	CHECK(store_write(0, d, 513) == INST_E_ARG);
	CHECK(call(INST_STORE_WRITE, d, 4, NULL, NULL) == INST_E_ARG); /* no data */
	CHECK(call(INST_STORE_WRITE, d, 3, NULL, NULL) == INST_E_ARG);
	CHECK(writes == w0 + 4);                                 /* refused = not written */

	/* STORE_READ: 1..32 blocks at offset 0..63, offset + count <= 64, from w + off */
	CHECK(store_read(0, 1, &b, &n) == INST_OK && n == 512 && !memcmp(b, d, 512));
	CHECK(store_read(32, 32, &b, &n) == INST_OK && n == INST_SONG_MAX &&
	      !memcmp(b, d, INST_SONG_MAX));
	CHECK(store_read(63, 1, &b, &n) == INST_OK && n == 512 && !memcmp(b, d + 512, 512));
	CHECK(store_read(0, 0, &b, &n) == INST_E_ARG);
	CHECK(store_read(0, 33, &b, &n) == INST_E_ARG);
	CHECK(store_read(64, 1, &b, &n) == INST_E_ARG);
	CHECK(store_read(63, 2, &b, &n) == INST_E_ARG);
	CHECK(store_read(33, 32, &b, &n) == INST_E_ARG);
	CHECK(store_read(0xFFFFFFFFu, 2, &b, &n) == INST_E_ARG);
	CHECK(call(INST_STORE_READ, d, 5, NULL, NULL) == INST_E_ARG);
	CHECK(call(INST_STORE_READ, d, 7, NULL, NULL) == INST_E_ARG);
	read_fail_at = reads;
	CHECK(store_read(0, 1, &b, &n) == INST_E_IO);
	read_fail_at = -1;

	/* put() itself refuses (a capacity the guard rejects), and a failed write says so */
	st.blocks = 2 * LK_LIB_BLOCKS;
	w0 = writes;
	CHECK(store_write(0, d, 512) == INST_E_GUARD && writes == w0);
	st.blocks = CAP;
	write_fail_at = writes;
	CHECK(store_write(0, d, 512) == INST_E_IO);
	write_fail_at = -1;

	/* nothing in area MiB 0 outside sp-1ll's window: the engine's blocks, the other stores */
	for (size_t i = 0; i < 2048u * LK_BLOCK; i++) {
		if (mods[i] && (i / LK_BLOCK < SP1LL - AREA || i / LK_BLOCK >= SP1LL - AREA + 64)) {
			CHECK(0);
			break;
		}
	}
}

/* ---- STATS (proto 6): the platform's counters, in order; no card needed ---- */

static bool stats_cleared;

static void f_stats(uint32_t v[INST_STATS_X], bool clear)
{
	for (uint32_t i = 0; i < INST_STATS_X; i++) {
		v[i] = 0x01020304u * (i + 1);
	}
	stats_cleared = clear;
}

static uint32_t f_clock(void) /* + 1 per read: every timed phase counts 1 */
{
	static uint32_t t;

	return t++;
}

static void test_stats(void)
{
	static const struct inst_io sio = {f_read, f_write, f_stats, NULL};
	const uint8_t keep[4] = {0}, clear[4] = {1};
	uint8_t *b;
	size_t n;
	uint32_t v;

	inst_init(&st, &fio, 0); /* no hook: all zero */
	CHECK(call(INST_STATS, keep, 4, &b, &n) == INST_OK && n == 4 * INST_STATS_N);
	for (size_t i = 0; i < n; i++) {
		CHECK(b[i] == 0);
	}
	inst_init(&st, &sio, 0);
	CHECK(call(INST_STATS, clear, 4, &b, &n) == INST_OK && n == 56 && stats_cleared);
	for (uint32_t i = 0; i < INST_STATS_N; i++) {
		memcpy(&v, b + 4 * i, 4);
		CHECK(v == 0x01020304u * (i + 1));
	}
	CHECK(call(INST_STATS, keep, 4, NULL, NULL) == INST_OK && !stats_cleared);
	const uint8_t cpu[4] = {2};

	CHECK(call(INST_STATS, cpu, 4, &b, &n) == INST_OK && n == 68 && !stats_cleared);
	memcpy(&v, b + 64, 4);
	CHECK(v == 0x01020304u * 17);
	const uint8_t phase[4] = {6}; /* proto 8: CPU + phases; bit 2 alone means the same */

	CHECK(call(INST_STATS, phase, 4, &b, &n) == INST_OK && n == 84 && !stats_cleared);
	memcpy(&v, b + 80, 4);
	CHECK(v == 0x01020304u * 21);
	CHECK(call(INST_STATS, (const uint8_t[4]){4}, 4, NULL, &n) == INST_OK && n == 84);
	/* the clock hook times decode and the crc32 check of every frame */
	static const struct inst_io cio = {f_read, f_write, f_stats, f_clock};

	inst_init(&st, &cio, 0);
	CHECK(call(INST_STATS, keep, 4, NULL, NULL) == INST_OK);
	CHECK(st.decode_cyc == 1 && st.crc_cyc == 1);
	CHECK(call(INST_STATS, NULL, 0, NULL, NULL) == INST_E_ARG);
	CHECK(call(INST_STATS, clear, 3, NULL, NULL) == INST_E_ARG);
	inst_init(&st, &fio, CAP);
}

int main(void)
{
	lib = calloc(LK_LIB_BLOCKS, LK_BLOCK);
	mods = calloc(16u * 2048, LK_BLOCK);
	songs = calloc(SONGS, LK_BLOCK);
	stail = calloc(STAIL, LK_BLOCK);
	if (!lib || !mods || !songs || !stail) {
		return 2;
	}
	test_cobs();
	test_guard();
	test_rx_bytes();
	test_protocol();
	test_status();
	test_push();
	test_faults();
	test_launcher_installs_it();
	test_mods();
	test_songs();
	test_jams();
	test_store();
	test_stats();
	printf("%s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
	free(lib);
	free(mods);
	free(songs);
	free(stail);
	return fails != 0;
}
