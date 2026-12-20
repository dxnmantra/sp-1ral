/*
 * Launcher core: pure logic, no hardware access (see core.h).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <string.h>
#include <sprl/status.h>
#include "core.h"

/* ---- CRC-32 (IEEE 802.3, reflected 0xEDB88320, init/xorout 0xFFFFFFFF) ----
 * Same result as Zephyr crc32_ieee() and zlib.crc32(). Byte table in RAM (1 KB, built on
 * first use): the boot check runs it over the whole app image.
 */
static uint32_t crc_tab[256];

uint32_t lk_crc32_update(uint32_t crc, const void *data, size_t len)
{
	const uint8_t *p = data;

	if (crc_tab[1] == 0) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;

			for (int k = 0; k < 8; k++) {
				c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
			}
			crc_tab[i] = c;
		}
	}
	crc = ~crc;
	/* A word at a time (little-endian): one flash load per 4 bytes, ~6 cycles/byte on the
	 * M4 instead of ~14 (estimate).
	 */
	for (; len >= 4; len -= 4, p += 4) {
		uint32_t w;

		memcpy(&w, p, 4);
		crc ^= w;
		crc = (crc >> 8) ^ crc_tab[crc & 0xFFu];
		crc = (crc >> 8) ^ crc_tab[crc & 0xFFu];
		crc = (crc >> 8) ^ crc_tab[crc & 0xFFu];
		crc = (crc >> 8) ^ crc_tab[crc & 0xFFu];
	}
	while (len--) {
		crc = (crc >> 8) ^ crc_tab[(crc ^ *p++) & 0xFFu];
	}
	return ~crc;
}

uint32_t lk_crc32(const void *data, size_t len)
{
	return lk_crc32_update(0, data, len);
}

/* ---- SHA-256 (FIPS 180-4) ----
 * Plain, size-first implementation: the launcher has 64 KB and no crypto library.
 */
static const uint32_t K[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
	0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
	0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
	0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
	0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
	0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
	0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
	0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
	0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(uint32_t st[8], const uint8_t *b)
{
	uint32_t w[64], s[8];

	for (int i = 0; i < 16; i++) {
		w[i] = (uint32_t)b[4 * i] << 24 | (uint32_t)b[4 * i + 1] << 16 |
		       (uint32_t)b[4 * i + 2] << 8 | b[4 * i + 3];
	}
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	memcpy(s, st, sizeof(s));
	for (int i = 0; i < 64; i++) {
		uint32_t t1 = s[7] + (ROR(s[4], 6) ^ ROR(s[4], 11) ^ ROR(s[4], 25)) +
			      ((s[4] & s[5]) ^ (~s[4] & s[6])) + K[i] + w[i];
		uint32_t t2 = (ROR(s[0], 2) ^ ROR(s[0], 13) ^ ROR(s[0], 22)) +
			      ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));

		memmove(&s[1], &s[0], 7 * sizeof(uint32_t));
		s[4] += t1;
		s[0] = t1 + t2;
	}
	for (int i = 0; i < 8; i++) {
		st[i] += s[i];
	}
}

void lk_sha256_init(struct lk_sha256 *c)
{
	static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
				       0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

	memcpy(c->st, iv, sizeof(iv));
	c->len = 0;
}

void lk_sha256_update(struct lk_sha256 *c, const void *data, size_t len)
{
	const uint8_t *p = data;

	while (len) {
		size_t used = c->len % 64, n = 64 - used < len ? 64 - used : len;

		memcpy(c->buf + used, p, n);
		c->len += n;
		p += n;
		len -= n;
		if (c->len % 64 == 0) {
			sha256_block(c->st, c->buf);
		}
	}
}

void lk_sha256_final(struct lk_sha256 *c, uint8_t out[32])
{
	uint64_t bits = c->len * 8u;
	uint8_t pad[72] = {0x80};
	size_t used = c->len % 64, n = (used < 56 ? 56 : 120) - used;

	for (int i = 0; i < 8; i++) {
		pad[n + i] = (uint8_t)(bits >> (56 - 8 * i));
	}
	lk_sha256_update(c, pad, n + 8);
	for (int i = 0; i < 8; i++) {
		out[4 * i] = (uint8_t)(c->st[i] >> 24);
		out[4 * i + 1] = (uint8_t)(c->st[i] >> 16);
		out[4 * i + 2] = (uint8_t)(c->st[i] >> 8);
		out[4 * i + 3] = (uint8_t)c->st[i];
	}
}

void lk_sha256(const void *data, size_t len, uint8_t out[32])
{
	struct lk_sha256 c;

	lk_sha256_init(&c);
	lk_sha256_update(&c, data, len);
	lk_sha256_final(&c, out);
}

/* ---- image checks ---- */

bool lk_vectors_ok(const uint32_t vec[2], uint32_t load_addr, uint32_t size)
{
	uint32_t sp = vec[0], pc = vec[1];

	return sp > LK_RAM_START && sp <= SPRL_HANDOFF_ADDR && (pc & 1u) &&
	       (pc & ~1u) >= load_addr && (pc & ~1u) < load_addr + size;
}

static bool all_zero(const uint8_t *p, size_t n)
{
	while (n--) {
		if (*p++) {
			return false;
		}
	}
	return true;
}

bool lk_header_ok(const struct sprl_image_header *h)
{
	/* flags/reserved must be 0 (CONTRACTS §3): a future flag must not be
	 * accepted silently by this launcher.
	 */
	return memcmp(h->magic, SPRL_IMG_MAGIC, sizeof(h->magic)) == 0 && h->abi == SPRL_ABI &&
	       h->hdr_size == SPRL_IMG_HDR_SIZE &&
	       h->crc32 == lk_crc32(h, offsetof(struct sprl_image_header, crc32)) &&
	       h->flags == 0 && all_zero(h->reserved, sizeof(h->reserved)) &&
	       h->load_addr == SPRL_APP_ADDR && h->image_size > 8u &&
	       h->image_size <= SPRL_APP_SIZE;
}

bool lk_lstate_ok(const struct sprl_lstate *s)
{
	return s->magic == SPRL_LSTATE_MAGIC && s->abi == SPRL_ABI && s->size == sizeof(*s) &&
	       s->crc32 == (lk_crc32(s, offsetof(struct sprl_lstate, crc32)) ^ SPRL_LSTATE_CRC_XOR);
}

void lk_lstate_seal(struct sprl_lstate *s)
{
	s->magic = SPRL_LSTATE_MAGIC;
	s->abi = SPRL_ABI;
	s->size = sizeof(*s);
	s->crc32 = lk_crc32(s, offsetof(struct sprl_lstate, crc32)) ^ SPRL_LSTATE_CRC_XOR;
}

#define TAG_CRC_OFF (SPRL_TAG_OFF + offsetof(struct sprl_app_tag, crc32))

static void feed_cb(void (*feed)(void))
{
	if (feed) {
		feed();
	}
}

static bool tag_fields_ok(const struct sprl_app_tag *t)
{
	return t->magic == SPRL_TAG_MAGIC && t->abi == SPRL_ABI && t->size == sizeof(*t) &&
	       t->image_size > SPRL_TAG_OFF + sizeof(*t) && t->image_size <= SPRL_APP_SIZE;
}

uint32_t lk_tag_size(const uint8_t *app, void (*feed)(void))
{
	static const uint8_t zero[4];
	struct sprl_app_tag t;
	uint32_t crc;

	memcpy(&t, app + SPRL_TAG_OFF, sizeof(t));
	if (!tag_fields_ok(&t)) {
		return 0;
	}
	crc = lk_crc32_update(0, app, TAG_CRC_OFF);
	crc = lk_crc32_update(crc, zero, sizeof(zero));
	for (uint32_t off = TAG_CRC_OFF + 4; off < t.image_size; off += LK_PAGE) {
		uint32_t n = t.image_size - off < LK_PAGE ? t.image_size - off : LK_PAGE;

		crc = lk_crc32_update(crc, app + off, n);
		feed_cb(feed); /* ~4 KB per feed */
	}
	return crc == t.crc32 ? t.image_size : 0;
}

void lk_tag_chk_update(struct lk_tag_chk *c, const uint8_t *p, uint32_t n)
{
	static const uint8_t zero[1];

	for (uint32_t i = 0; i < n;) {
		uint32_t o = c->off + i, k = n - i;

		if (o >= SPRL_TAG_OFF && o < SPRL_TAG_OFF + sizeof(c->tag)) {
			/* tag bytes one at a time: copy out, crc field counts as 0 */
			((uint8_t *)&c->tag)[o - SPRL_TAG_OFF] = p[i];
			c->crc = lk_crc32_update(c->crc, o >= TAG_CRC_OFF ? zero : p + i, 1);
			i++;
			continue;
		}
		if (o < SPRL_TAG_OFF && k > SPRL_TAG_OFF - o) {
			k = SPRL_TAG_OFF - o;
		}
		c->crc = lk_crc32_update(c->crc, p + i, k);
		i += k;
	}
	c->off += n;
}

bool lk_tag_chk_ok(const struct lk_tag_chk *c, uint32_t image_size)
{
	return tag_fields_ok(&c->tag) && c->tag.image_size == image_size && c->tag.crc32 == c->crc;
}

bool lk_app_ok(const struct sprl_lstate *s, const uint8_t *app, void (*feed)(void))
{
	bool rec = s != NULL && lk_lstate_ok(s);
	uint32_t vec[2], size;

	if (rec && LK_LSTATE_PENDING(s) != 0) {
		return false; /* install in progress: never a jump, and no crc needed */
	}
	size = lk_tag_size(app, feed);
	memcpy(vec, app, sizeof(vec));
	if (size == 0 || !lk_vectors_ok(vec, SPRL_APP_ADDR, size)) {
		return false; /* no tag (stock TE, garbage), bad crc, bad vectors */
	}
	return !rec || LK_LSTATE_SIZE(s) == size;
}

bool lk_flash_range_ok(uint32_t addr, uint32_t len)
{
	uint32_t end = addr + len;

	if (len == 0 || end < addr) {
		return false;
	}
	return (addr >= SPRL_APP_ADDR && end <= SPRL_APP_ADDR + SPRL_APP_SIZE) ||
	       (addr >= LK_LSTATE_ADDR && end <= LK_LSTATE_ADDR + LK_PAGE);
}

/* ---- install ---- */

/* Static, not on the main stack. The launcher runs one install at a time. */
static struct sprl_image_header hdr;
static struct lk_sha256 sha;

static void feed(const struct lk_io *io)
{
	feed_cb(io->feed);
}

/* Erase + write one page (or less, at a page start) and read it back. */
static int put(const struct lk_io *io, uint32_t addr, const void *data, uint32_t len)
{
	int err = io->erase(addr);

	if (!err) {
		err = io->write(addr, data, len);
	}
	if (!err && memcmp(io->map(addr), data, len) != 0) {
		err = -EIO;
	}
	return err;
}

/* Image page p (image bytes p*4 KB..) from the slot: slot byte 256 + k = image byte k,
 * so 9 blocks from block p*8, page at buf + 256. Tail past image_size = 0xFF (erased).
 */
static uint8_t *slot_page(const struct lk_io *io, uint32_t lba, uint32_t p, uint8_t *buf)
{
	uint8_t *page = buf + SPRL_IMG_HDR_SIZE;
	uint32_t left = hdr.image_size - p * LK_PAGE;

	if (io->read(lba + p * (LK_PAGE / LK_BLOCK), buf, 9)) {
		return NULL;
	}
	if (left < LK_PAGE) {
		memset(page + left, 0xFF, LK_PAGE - left);
	}
	return page;
}

static uint32_t page_len(uint32_t p)
{
	uint32_t left = hdr.image_size - p * LK_PAGE;

	return left < LK_PAGE ? left : LK_PAGE;
}

/* Per page of pass `pass` (0 hash, 1 copy, 2 verify) of lk_install. */
static void progress(const struct lk_io *io, uint32_t pass, uint32_t p, uint32_t pages)
{
	if (io->progress) {
		io->progress(pass * pages + p + 1, 3 * pages);
	}
}

static bool flash_sha_ok(const struct lk_io *io, uint32_t pages)
{
	uint8_t got[32];

	lk_sha256_init(&sha);
	for (uint32_t p = 0; p < pages; p++) {
		lk_sha256_update(&sha, io->map(SPRL_APP_ADDR + p * LK_PAGE), page_len(p));
		feed(io);
		progress(io, 2, p, pages);
	}
	lk_sha256_final(&sha, got);
	return memcmp(got, hdr.sha256, 32) == 0;
}

static int lstate_put(const struct lk_io *io, struct sprl_lstate *s)
{
	lk_lstate_seal(s);
	return put(io, LK_LSTATE_ADDR, s, sizeof(*s));
}

int lk_install(const struct lk_io *io, uint32_t slot, uint32_t slot_lba, uint8_t *buf)
{
	const struct sprl_lstate *cur = (const void *)io->map(LK_LSTATE_ADDR);
	bool had = lk_lstate_ok(cur);
	struct sprl_lstate s;
	uint8_t got[32];
	uint32_t pages;
	int err;

	if (io->read(slot_lba, buf, 1)) {
		return -EIO;
	}
	memcpy(&hdr, buf, sizeof(hdr));
	if (!lk_header_ok(&hdr)) {
		return -ENOENT;
	}
	pages = (hdr.image_size + LK_PAGE - 1) / LK_PAGE;

	/* Already in the app slot? Needs a complete lstate for exactly this image AND the
	 * flash hashing to it; then only the slot number changes.
	 */
	if (had && LK_LSTATE_SIZE(cur) == hdr.image_size &&
	    memcmp(cur->app_sha256, hdr.sha256, 32) == 0 &&
	    lk_app_ok(cur, io->map(SPRL_APP_ADDR), io->feed) && flash_sha_ok(io, pages)) {
		if (cur->selected_slot == slot) {
			return 0;
		}
		s = *cur;
		s.selected_slot = slot;
		return lstate_put(io, &s);
	}

	/* 1. Prove the library image before anything is erased, and
	 *    that it carries a valid app tag for exactly its size: an image the boot
	 *    check would refuse must not cost the working app.
	 */
	struct lk_tag_chk tc = {0};

	lk_sha256_init(&sha);
	for (uint32_t p = 0; p < pages; p++) {
		uint8_t *page = slot_page(io, slot_lba, p, buf);

		if (page == NULL) {
			return -EIO;
		}
		lk_sha256_update(&sha, page, page_len(p));
		lk_tag_chk_update(&tc, page, page_len(p)); /* a tiny image has no tag: refused */
		feed(io);
		progress(io, 0, p, pages);
	}
	lk_sha256_final(&sha, got);
	if (memcmp(got, hdr.sha256, 32) != 0) {
		return -EBADMSG;
	}
	if (!lk_tag_chk_ok(&tc, hdr.image_size)) {
		return -ENOEXEC;
	}

	/* 2. lstate PENDING: from here until step 5, lk_app_ok() says no. */
	memset(&s, 0, sizeof(s));
	s.selected_slot = slot;
	memcpy(s.app_sha256, hdr.sha256, 32);
	s.swap_count = had ? cur->swap_count + 1 : 1;
	LK_LSTATE_SIZE(&s) = hdr.image_size;
	LK_LSTATE_PENDING(&s) = LK_PENDING;
	err = lstate_put(io, &s);
	if (err) {
		return err;
	}

	/* 3. Erase page 0 (the vector table) first and write it last, its two vector words
	 *    after the rest of it (CONTRACTS §5). Belt and braces under PENDING: even with
	 *    the lstate lost mid-copy, the no-lstate fallback never sees sane vectors in
	 *    front of a half image (and its tag crc would fail anyway).
	 */
	err = io->erase(SPRL_APP_ADDR);
	for (uint32_t p = 1; !err && p < pages; p++) {
		const uint8_t *page = slot_page(io, slot_lba, p, buf);

		err = page ? put(io, SPRL_APP_ADDR + p * LK_PAGE, page, LK_PAGE) : -EIO;
		feed(io);
		progress(io, 1, p - 1, pages); /* page 0 counts last, when it is written */
	}
	if (!err) {
		const uint8_t *page = slot_page(io, slot_lba, 0, buf);

		err = page ? io->write(SPRL_APP_ADDR + 8, page + 8, LK_PAGE - 8) : -EIO;
		if (!err) {
			err = io->write(SPRL_APP_ADDR, page, 8);
		}
		if (!err && memcmp(io->map(SPRL_APP_ADDR), page, LK_PAGE) != 0) {
			err = -EIO;
		}
		progress(io, 1, pages - 1, pages);
	}
	if (err) {
		return err;
	}

	/* 4. The flash holds the image, 5. mark it complete. */
	if (!flash_sha_ok(io, pages)) {
		return -EBADMSG;
	}
	LK_LSTATE_PENDING(&s) = 0;
	return lstate_put(io, &s);
}

uint32_t lk_err_code(int err)
{
	switch (err) {
	case -ENOENT:
		return SPRL_ERR_NOIMAGE;
	case -EBADMSG:
		return SPRL_ERR_CORRUPT;
	case -ENOEXEC:
		return SPRL_ERR_NOTAPP;
	default:
		return SPRL_ERR_IO;
	}
}

int lk_adopt(const struct lk_io *io)
{
	const struct sprl_lstate *cur = (const void *)io->map(LK_LSTATE_ADDR);
	const uint8_t *app = io->map(SPRL_APP_ADDR);
	struct sprl_lstate s;
	uint32_t size;

	if (!lk_app_ok(NULL, app, io->feed)) {
		return -ENOENT;
	}
	memset(&s, 0, sizeof(s));
	s.selected_slot = SPRL_SLOT_UNKNOWN;
	s.swap_count = lk_lstate_ok(cur) ? cur->swap_count : 0; /* read before the erase */
	/* Trust the tag (just checked), record its size */
	memcpy(&size, app + SPRL_TAG_OFF + offsetof(struct sprl_app_tag, image_size), sizeof(size));
	LK_LSTATE_SIZE(&s) = size;
	return lstate_put(io, &s);
}

/* ---- boot decision ---- */

uint32_t lk_menu_key(uint32_t sel, enum lk_mkey k)
{
	sel %= LK_SLOTS;
	switch (k) {
	case LK_MK_PLAY:
		return sel ^ 4u;
	case LK_MK_NEXT:
		return (sel + LK_PAGE_SLOTS) % LK_SLOTS;
	case LK_MK_PREV:
		return (sel + LK_SLOTS - LK_PAGE_SLOTS) % LK_SLOTS;
	default:
		return k <= LK_MK_TRACK4 ? (sel & ~3u) | (uint32_t)k : sel;
	}
}

uint32_t lk_menu_start(const struct sprl_lstate *s)
{
	return lk_lstate_ok(s) && s->selected_slot < LK_SLOTS ? s->selected_slot : 0;
}

uint32_t lk_breath(uint32_t ms, uint32_t lo, uint32_t hi)
{
	uint32_t ph = ms % LK_BREATH_MS, half = LK_BREATH_MS / 2;
	uint32_t x = (ph < half ? ph : LK_BREATH_MS - ph) * 1024u / half; /* 0..1024 */
	uint32_t y = (uint32_t)((uint64_t)x * x * (3u * 1024u - 2u * x) >> 20); /* smoothstep */

	return hi <= lo ? lo : lo + (uint32_t)((uint64_t)(hi - lo) * y / 1024u);
}

/* GPREGRET2 values another reader may act on, never one of ours (CONTRACTS §2a):
 * CircuitPython's DFU magic GPREGRET | GPREGRET2 << 8 == 0x7EB3 puts 0x7E in GPREGRET2,
 * a reported 0x1A96 puts 0x1A there; the TE bootloader may read either.
 */
#define LK_NOT_OURS(c)                                                                     \
	((c) != SPRL_GPREGRET2_OPEN_MENU && (c) != SPRL_GPREGRET2_LAUNCH &&                \
	 (c) != SPRL_GPREGRET2_REFUSED && (c) != SPRL_GPREGRET2_FAULT &&                   \
	 ((c) < SPRL_GPREGRET2_BOOT_SLOT || (c) >= SPRL_GPREGRET2_BOOT_SLOT + 32u) &&      \
	 ((c) < SPRL_GPREGRET2_BOOT_SLOT_HI || (c) >= SPRL_GPREGRET2_BOOT_SLOT_HI + 32u))
BUILD_ASSERT(LK_NOT_OURS(0x7Eu) && LK_NOT_OURS(0x1Au), "GPREGRET2 code collides with DFU magic");

bool lk_gpregret2_ours(uint8_t g)
{
	return g == SPRL_GPREGRET2_OPEN_MENU || g == SPRL_GPREGRET2_LAUNCH ||
	       g == SPRL_GPREGRET2_REFUSED || g == SPRL_GPREGRET2_FAULT ||
	       sprl_gpregret2_slot(g) >= 0;
}

uint32_t lk_boot_reason(const struct lk_inputs *in)
{
	bool fault = (in->resetreas & LK_RR_SREQ) && in->gpregret2 == SPRL_GPREGRET2_FAULT;

	return (in->resetreas & ~SPRL_BOOT_FAULT) | (fault ? SPRL_BOOT_FAULT : 0u);
}

enum lk_action lk_decide(const struct lk_inputs *in, uint32_t *slot)
{
	uint32_t r = in->resetreas;
	uint8_t g = in->gpregret2;
	/* A request is real only after a plain soft reset: SREQ and nothing else (DIF =
	 * debugger attached is allowed). RESETREAS accumulates, so SREQ|DOG means a
	 * watchdog reset in an app that didn't clear it: not a request.
	 */
	bool req = (r & LK_RR_SREQ) && !(r & ~(LK_RR_SREQ | LK_RR_DIF));

	/* 0. Our own fast path refused LAUNCH this boot. Main never sees
	 *    LAUNCH itself unless the fast path is compiled out. Relaunching would loop.
	 */
	if (g == SPRL_GPREGRET2_REFUSED || g == SPRL_GPREGRET2_LAUNCH) {
		return LK_MENU_SAFE;
	}

	/* 1. A crash: watchdog (incl. the SDK's Function-held dead-man), lock-up, or the
	 *    SDK fatal handler's FAULT before its soft reset. Checked before VBUS, so a
	 *    crash during a charge wake still lands in the safe menu. A WDT reset keys on
	 *    RESETREAS.DOG only: GPREGRET2 reads 0 after it on hardware.
	 *    Power loss counts too: no reset bit (DIF aside) = power-on or brownout reset,
	 *    i.e. the battery was unplugged or ran flat. GPREGRET2 and RAM are gone then, so
	 *    an app may have been cut off mid-run: don't start it unasked. The TE bootloader
	 *    passes RESETREAS through (OFF, VBUS, SREQ and DOG all reach us), and every path
	 *    we or the SDK take leaves a bit (SREQ, OFF, VBUS, DOG), so 0 means no clean exit.
	 */
	if ((r & (LK_RR_DOG | LK_RR_LOCKUP)) || (r & ~LK_RR_DIF) == 0 ||
	    ((r & LK_RR_SREQ) && g == SPRL_GPREGRET2_FAULT)) {
		return LK_MENU_SAFE;
	}

	/* 2. GPREGRET2, primary channel. */
	if (req) {
		if (g == SPRL_GPREGRET2_OPEN_MENU) {
			return LK_MENU;
		}
		if (sprl_gpregret2_slot(g) >= 0) {
			*slot = (uint32_t)sprl_gpregret2_slot(g);
			return LK_INSTALL_SLOT;
		}
	}

	/* 3. Woken from SYSTEM_OFF by USB, not by Function: charge, don't boot. */
	if ((r & LK_RR_VBUS) && !(r & LK_RR_OFF)) {
		return LK_CHARGE;
	}

	/* 4. RAM handoff block, best effort, same soft-reset gate. */
	if (req && in->ram_valid) {
		if (in->ram_request == SPRL_REQ_OPEN_MENU) {
			return LK_MENU;
		}
		if (in->ram_request == SPRL_REQ_BOOT_SLOT) {
			if (in->ram_arg >= LK_SLOTS) {
				return LK_MENU;
			}
			*slot = in->ram_arg;
			return LK_INSTALL_SLOT;
		}
	}

	/* 5. Menu combo at power-on, 6. the app if it is good, else the menu. */
	if (in->menu_combo || !in->app_ok) {
		return LK_MENU;
	}
	return LK_BOOT_APP;
}
