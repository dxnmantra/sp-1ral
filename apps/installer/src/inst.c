/*
 * Installer core, see inst.h and docs/CONTRACTS.md §6.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include "inst.h"

/* An image always fits its slot behind its header. */
BUILD_ASSERT(SPRL_IMG_HDR_SIZE + SPRL_APP_SIZE <= INST_SLOT_BYTES);

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

/* ---- COBS ---- */

size_t inst_cobs_encode(const uint8_t *in, size_t n, uint8_t *out)
{
	size_t o = 1, code_at = 0;
	uint8_t code = 1;

	for (size_t i = 0; i < n; i++) {
		if (in[i] == 0) {
			out[code_at] = code;
			code_at = o++;
			code = 1;
			continue;
		}
		out[o++] = in[i];
		if (++code == 0xFF) {
			out[code_at] = code;
			code_at = o++;
			code = 1;
		}
	}
	out[code_at] = code;
	return o;
}

size_t inst_cobs_decode(const uint8_t *in, size_t n, uint8_t *out)
{
	size_t i = 0, o = 0;

	while (i < n) {
		uint8_t code = in[i++];

		if (code == 0 || code - 1u > n - i) {
			return SIZE_MAX;
		}
		for (uint8_t k = 1; k < code; k++) {
			if (in[i] == 0) {
				return SIZE_MAX;
			}
			out[o++] = in[i++];
		}
		if (code != 0xFF && i < n) {
			out[o++] = 0;
		}
	}
	return o;
}

/* ---- library geometry + the write guard ---- */

uint32_t inst_slot_lba(uint32_t cap, uint32_t slot)
{
	return cap - LK_LIB_BLOCKS + slot * LK_SLOT_BLOCKS;
}

uint32_t inst_mod_lba(uint32_t cap, uint32_t slot)
{
	return cap - LK_LIB_BLOCKS - SPRL_MOD_AREA_BLOCKS + (slot + 1) * SPRL_MOD_SLOT_BLOCKS;
}

uint32_t inst_store_lba(uint32_t cap)
{
	return sprl_store_window(cap, INST_STORE_OWNER);
}

/* n >= 1 blocks at lba, all in [lo, hi) */
static bool inside(uint32_t lo, uint32_t hi, uint32_t lba, uint32_t n)
{
	return n != 0 && lba >= lo && lba < hi && n <= hi - lba;
}

bool inst_write_ok(uint32_t cap, uint32_t lba, uint32_t n)
{
	if (cap <= 2u * LK_LIB_BLOCKS) {
		return false;
	}
	uint32_t lib = inst_slot_lba(cap, 0);                          /* lib_start */
	uint32_t mods = inst_mod_lba(cap, 0);                          /* area + 2048 */
	uint32_t cat = SPRL_SONG_CAT, sw = inst_store_lba(cap);

	return inside(lib, lib + LK_SLOTS * LK_SLOT_BLOCKS, lba, n) ||  /* lib_start + 64 MiB = cap */
	       inside(mods, mods + SPRL_MOD_SLOTS * SPRL_MOD_SLOT_BLOCKS, lba, n) || /* = lib_start */
	       inside(SPRL_SONG_DATA, sprl_song_data_end(cap), lba, n) ||    /* area - 8192 */
	       inside(cat, cat + SPRL_SONG_CAT_USED, lba, n) ||
	       inside(cat + SPRL_SONG_CAT_COPY, cat + SPRL_SONG_CAT_COPY + SPRL_SONG_CAT_USED, lba, n) ||
	       inside(sw, sw + SPRL_STORE_BLOCKS, lba, n); /* sp-1ll's store window only */
}

/* The only call of io->write in the installer: every eMMC write passes the guard. */
static int put(struct inst *st, uint32_t lba, const uint8_t *buf, uint32_t nb)
{
	if (!inst_write_ok(st->blocks, lba, nb)) {
		return INST_E_GUARD;
	}
	return st->io->write(lba, buf, nb) ? INST_E_IO : INST_OK;
}

/* Slot unit u: 0..63 = library slot u, LK_SLOTS + i = mod slot i. */
#define MOD_UNIT(i) (LK_SLOTS + (i))

static uint32_t unit_lba(const struct inst *st, uint32_t u)
{
	return u < LK_SLOTS ? inst_slot_lba(st->blocks, u) : inst_mod_lba(st->blocks, u - LK_SLOTS);
}

/* ---- commands ---- */

static uint8_t blk[LK_BLOCK];
static uint8_t wbuf[INST_MAX_DATA];
static struct sprl_image_header hdr;
static struct lk_sha256 sha;

void inst_init(struct inst *st, const struct inst_io *io, uint32_t blocks)
{
	memset(st, 0, sizeof(*st));
	st->io = io;
	st->blocks = blocks > 2u * LK_LIB_BLOCKS ? blocks : 0;
	st->open_slot = -1;
	st->image_slot = SPRL_SLOT_UNKNOWN;
}

static bool mod_header_ok(const uint8_t *b0)
{
	struct sprl_mod_hdr mh;

	memcpy(&mh, b0, sizeof(mh));
	return sprl_mod_hdr_ok(&mh, lk_crc32(b0, offsetof(struct sprl_mod_hdr, hdr_crc)));
}

/* Reads unit u's block 0 into blk: INST_OK if its header passes (library: the launcher's
 * check, hdr = it; mod slot: the engine's), INST_E_EMPTY if not, INST_E_IO.
 */
static int slot_header(struct inst *st, uint32_t u)
{
	if (st->io->read(unit_lba(st, u), blk, 1)) {
		return INST_E_IO;
	}
	if (u >= LK_SLOTS) {
		return mod_header_ok(blk) ? INST_OK : INST_E_EMPTY;
	}
	memcpy(&hdr, blk, sizeof(hdr));
	return lk_header_ok(&hdr) ? INST_OK : INST_E_EMPTY;
}

/* Block 0 <- zeros, then read back: the command fails unless the header no longer
 * passes, so a dropped write never leaves the old header valid.
 */
static int invalidate(struct inst *st, uint32_t u)
{
	int err;

	memset(blk, 0, sizeof(blk));
	err = put(st, unit_lba(st, u), blk, 1);
	if (err) {
		return err;
	}
	return slot_header(st, u) == INST_E_EMPTY ? INST_OK : INST_E_IO;
}

/* Block 0 written LAST, then read back. */
static int write_block0(struct inst *st, uint32_t lba, const uint8_t *b0)
{
	/* From here on the header may be on the card whatever the result (a write that
	 * lands but reports an error), so the next WRITE must invalidate again.
	 */
	st->open_slot = -1;
	int err = put(st, lba, b0, 1);

	if (err) {
		return err;
	}
	if (st->io->read(lba, blk, 1) || memcmp(blk, b0, LK_BLOCK) != 0) {
		return INST_E_IO;
	}
	return INST_OK;
}

static int cmd_info(struct inst *st, uint8_t *out, size_t *olen)
{
	uint32_t cap = st->blocks;

	memset(out, 0, 32);
	put16(out, SPRL_ABI);
	put16(out + 2, INST_PROTO);
	put32(out + 4, cap);
	put32(out + 8, cap ? cap - LK_LIB_BLOCKS : 0);
	out[12] = LK_SLOTS;
	out[13] = SPRL_MOD_SLOTS; /* proto 3 */
	put16(out + 14, INST_MAX_DATA);
	memcpy(out + 16, INST_VERSION, sizeof(INST_VERSION));
	*olen = 32;
	return INST_OK;
}

/* Reads only: the handoff copy taken at boot and the lstate page (never written here). */
static int cmd_status(struct inst *st, uint8_t *out, size_t *olen)
{
	const struct sprl_lstate *ls = st->lstate;
	bool ok = ls != NULL && lk_lstate_ok(ls);

	memset(out, 0, INST_STATUS_LEN);
	put32(out, st->handoff_valid ? st->boot_reason : 0);
	put32(out + 4, st->handoff_valid ? st->image_slot : SPRL_SLOT_UNKNOWN);
	put32(out + 8, ok ? ls->selected_slot : SPRL_SLOT_UNKNOWN);
	put32(out + 12, ok ? ls->swap_count : 0);
	out[16] = ok;
	out[17] = st->handoff_valid;
	*olen = INST_STATUS_LEN;
	return INST_OK;
}

/* u8 flags (bit 0 clear after the read, bit 1 + the CPU counters, bit 2 + the CPU and the
 * phase counters), 3 pad: the platform's timing counters.
 */
static int cmd_stats(struct inst *st, const uint8_t *a, uint8_t *out, size_t *olen)
{
	uint32_t v[INST_STATS_X] = {0},
		 n = a[0] & 4 ? INST_STATS_X : a[0] & 2 ? INST_STATS_C : INST_STATS_N;

	if (st->io->stats) {
		st->io->stats(v, a[0] & 1);
	}
	for (uint32_t i = 0; i < n; i++) {
		put32(out + 4 * i, v[i]);
	}
	*olen = 4 * n;
	return INST_OK;
}

static int cmd_list(struct inst *st, uint8_t *out, size_t *olen)
{
	for (uint32_t s = 0; s < LK_SLOTS; s++, out += 1 + SPRL_IMG_HDR_SIZE) {
		int err = slot_header(st, s);

		if (err == INST_E_IO) {
			return err;
		}
		out[0] = err == INST_OK;
		memcpy(out + 1, blk, SPRL_IMG_HDR_SIZE);
	}
	*olen = LK_SLOTS * (1 + SPRL_IMG_HDR_SIZE);
	return INST_OK;
}

static int cmd_mod_list(struct inst *st, uint8_t *out, size_t *olen)
{
	for (uint32_t s = 0; s < SPRL_MOD_SLOTS; s++, out += 1 + SPRL_MOD_HDR_SIZE) {
		int err = slot_header(st, MOD_UNIT(s));

		if (err == INST_E_IO) {
			return err;
		}
		out[0] = err == INST_OK;
		memcpy(out + 1, blk, SPRL_MOD_HDR_SIZE);
	}
	*olen = INST_MOD_LIST_LEN;
	return INST_OK;
}

/* Body first: the slot's header is invalidated before its first body write, and only
 * (MOD_)COMMIT writes a valid one, so a half-written slot is never valid. A mod file is at
 * most SPRL_MOD_MAX bytes, so MOD_WRITE stays in the slot's first 32 KiB.
 */
static int cmd_write(struct inst *st, uint32_t u, const uint8_t *a, size_t n)
{
	uint32_t off = get32(a + 4), len = (uint32_t)n - 8, nb = (len + LK_BLOCK - 1) / LK_BLOCK;
	uint32_t room = u < LK_SLOTS ? INST_SLOT_BYTES : SPRL_MOD_MAX;
	int err;

	if (len == 0 || len > INST_MAX_DATA || off % LK_BLOCK || off < LK_BLOCK ||
	    off > room || nb * LK_BLOCK > room - off) {
		return INST_E_ARG;
	}
	if (st->open_slot != (int)u) {
		err = invalidate(st, u);
		if (err) {
			return err;
		}
		st->open_slot = (int)u;
	}
	memcpy(wbuf, a + 8, len);
	memset(wbuf + len, 0xFF, nb * LK_BLOCK - len); /* tail of the last block */
	return put(st, unit_lba(st, u) + off / LK_BLOCK, wbuf, nb);
}

/* a + 4 = the mod slot's block 0: the 96-byte header + body bytes 0..415. Header checked
 * (the engine's check), the body read back, its sha256 and crc32 compared with the header,
 * and only then block 0 written (and read back): the header goes LAST.
 */
static int cmd_mod_commit(struct inst *st, uint32_t u, const uint8_t *a)
{
	const uint8_t *b0 = a + 4;
	const struct sprl_mod_hdr *mh = (const struct sprl_mod_hdr *)blk;
	uint32_t lba = unit_lba(st, u), size, done, crc, want_crc;
	uint8_t got[32], want[32];

	if (!mod_header_ok(b0)) {
		return INST_E_HEADER;
	}
	memcpy(blk, b0, LK_BLOCK);
	size = mh->body_len;
	want_crc = mh->body_crc;
	memcpy(want, mh->sha256, sizeof(want));
	done = size < LK_BLOCK - SPRL_MOD_HDR_SIZE ? size : LK_BLOCK - SPRL_MOD_HDR_SIZE;
	lk_sha256_init(&sha);
	lk_sha256_update(&sha, b0 + SPRL_MOD_HDR_SIZE, done);
	crc = lk_crc32(b0 + SPRL_MOD_HDR_SIZE, done);
	for (uint32_t b = 1; done < size; b++) {
		uint32_t k = size - done < LK_BLOCK ? size - done : LK_BLOCK;

		if (st->io->read(lba + b, blk, 1)) {
			return INST_E_IO;
		}
		lk_sha256_update(&sha, blk, k);
		crc = lk_crc32_update(crc, blk, k);
		done += k;
	}
	lk_sha256_final(&sha, got);
	if (memcmp(got, want, sizeof(got)) != 0) {
		return INST_E_SHA;
	}
	if (crc != want_crc) { /* the engine checks this one */
		return INST_E_HEADER;
	}
	return write_block0(st, lba, b0);
}

/* a + 4 = the slot's block 0: the 256-byte header + image bytes 0..255. Header checked,
 * the body read back from the eMMC, hashed and its app tag checked (the same
 * lk_tag_chk the launcher's install uses), and only then block 0 written (and read
 * back): the header goes LAST.
 */
static int cmd_commit(struct inst *st, uint32_t slot, const uint8_t *a)
{
	const uint8_t *b0 = a + 4;
	uint32_t lba = inst_slot_lba(st->blocks, slot), size, done;
	uint8_t got[32];
	struct lk_tag_chk tc = {0};

	memcpy(&hdr, b0, sizeof(hdr));
	if (!lk_header_ok(&hdr)) {
		return INST_E_HEADER;
	}
	size = hdr.image_size;
	done = size < LK_BLOCK - SPRL_IMG_HDR_SIZE ? size : LK_BLOCK - SPRL_IMG_HDR_SIZE;
	lk_sha256_init(&sha);
	lk_sha256_update(&sha, b0 + SPRL_IMG_HDR_SIZE, done);
	lk_tag_chk_update(&tc, b0 + SPRL_IMG_HDR_SIZE, done);
	for (uint32_t b = 1; done < size; b++) {
		uint32_t k = size - done < LK_BLOCK ? size - done : LK_BLOCK;

		if (st->io->read(lba + b, blk, 1)) {
			return INST_E_IO;
		}
		lk_sha256_update(&sha, blk, k);
		lk_tag_chk_update(&tc, blk, k);
		done += k;
	}
	lk_sha256_final(&sha, got);
	if (memcmp(got, hdr.sha256, sizeof(got)) != 0) {
		return INST_E_SHA;
	}
	if (!lk_tag_chk_ok(&tc, size)) { /* the launcher's install/boot rule */
		return INST_E_TAG;
	}
	return write_block0(st, lba, b0);
}

/* ---- sp-1ll song region + catalog (proto 4, CONTRACTS §12) ---- */

static uint8_t ebuf[INST_READ_MAX * LK_BLOCK]; /* catalog entries / SONG_CRC chunks */

static uint32_t cat_base(uint32_t copy)
{
	return SPRL_SONG_CAT + copy * SPRL_SONG_CAT_COPY;
}

/* Copy c's header into *h and its entries into ebuf if both check out (header, entries crc). */
static int cat_copy(struct inst *st, uint32_t c, struct sprl_cat_hdr *h, bool *valid)
{
	uint32_t nb;

	*valid = false;
	if (st->io->read(cat_base(c), blk, 1)) {
		return INST_E_IO;
	}
	memcpy(h, blk, sizeof(*h));
	if (!sprl_cat_hdr_ok(h, lk_crc32(blk, offsetof(struct sprl_cat_hdr, hdr_crc)),
			     sprl_song_data_end(st->blocks))) {
		return INST_OK;
	}
	nb = (h->count * SPRL_CAT_ENTRY + LK_BLOCK - 1) / LK_BLOCK;
	if (nb && st->io->read(cat_base(c) + 1, ebuf, nb)) {
		return INST_E_IO;
	}
	*valid = lk_crc32(ebuf, h->count * SPRL_CAT_ENTRY) == h->entries_crc;
	return INST_OK;
}

/* The active copy (the newer valid one; -1 none) and its seq + count. */
static int cat_active(struct inst *st, int *active, uint32_t *seq, uint32_t *count)
{
	struct sprl_cat_hdr h;
	bool valid;

	*active = -1;
	*seq = *count = 0;
	for (uint32_t c = 0; c < 2; c++) {
		int err = cat_copy(st, c, &h, &valid);

		if (err) {
			return err;
		}
		if (valid && (*active < 0 || sprl_cat_newer(h.seq, *seq))) {
			*active = (int)c;
			*seq = h.seq;
			*count = h.count;
		}
	}
	return INST_OK;
}

/* The copy a new catalog goes into: not the active one (none: copy 0). */
static int cat_inactive(struct inst *st, uint32_t *copy, int *active, uint32_t *seq)
{
	uint32_t count;
	int err = cat_active(st, active, seq, &count);

	*copy = *active == 0 ? 1 : 0;
	return err;
}

static int cmd_song_info(struct inst *st, uint8_t *out, size_t *olen)
{
	uint32_t seq, count;
	int active, err = cat_active(st, &active, &seq, &count);

	if (err) {
		return err;
	}
	memset(out, 0, INST_SONG_INFO_LEN);
	put32(out, SPRL_SONG_CAT);
	put32(out + 4, SPRL_SONG_DATA);
	put32(out + 8, sprl_song_data_end(st->blocks));
	put32(out + 12, seq);
	put16(out + 16, (uint16_t)count);
	out[18] = active < 0 ? 0xFF : (uint8_t)active;
	put32(out + 20, INST_SONG_MAX);
	*olen = INST_SONG_INFO_LEN;
	return INST_OK;
}

/* Whole blocks, 1..32 of them */
static bool song_len_ok(size_t len)
{
	return len != 0 && len % LK_BLOCK == 0 && len <= INST_SONG_MAX;
}

/* u32 block, data: songs only; the guard alone decides (song data range). */
static int cmd_song_write(struct inst *st, const uint8_t *a, size_t n)
{
	uint32_t lba = get32(a);

	if (!song_len_ok(n - 4)) {
		return INST_E_ARG;
	}
	if (!sprl_song_inside(SPRL_SONG_DATA, sprl_song_data_end(st->blocks), lba,
			      (uint32_t)(n - 4) / LK_BLOCK)) {
		return INST_E_GUARD;
	}
	return put(st, lba, a + 4, (uint32_t)(n - 4) / LK_BLOCK);
}

/* Reads only, inside [catalog, data end). */
static bool read_ok(struct inst *st, uint32_t lba, uint32_t nb)
{
	return sprl_song_inside(SPRL_SONG_CAT, sprl_song_data_end(st->blocks), lba, nb);
}

static int cmd_song_crc(struct inst *st, const uint8_t *a, uint8_t *out, size_t *olen)
{
	uint32_t lba = get32(a), nb = get32(a + 4), crc = 0;

	if (nb == 0 || nb > INST_CRC_MAX || !read_ok(st, lba, nb)) {
		return INST_E_ARG;
	}
	for (uint32_t done = 0; done < nb;) {
		uint32_t k = nb - done < INST_READ_MAX ? nb - done : INST_READ_MAX;

		if (st->io->read(lba + done, ebuf, k)) {
			return INST_E_IO;
		}
		crc = lk_crc32_update(crc, ebuf, k * LK_BLOCK);
		done += k;
	}
	put32(out, crc);
	*olen = 4;
	return INST_OK;
}

static int cmd_region_read(struct inst *st, const uint8_t *a, uint8_t *out, size_t *olen)
{
	uint32_t lba = get32(a), nb = (uint32_t)a[4] | (uint32_t)a[5] << 8;

	if (nb == 0 || nb > INST_READ_MAX || !read_ok(st, lba, nb)) {
		return INST_E_ARG;
	}
	if (st->io->read(lba, out, nb)) {
		return INST_E_IO;
	}
	*olen = nb * LK_BLOCK;
	return INST_OK;
}

/* u8 copy, 3 pad, u32 block offset (1..32), entry blocks: only into the inactive copy. */
static int cmd_cat_write(struct inst *st, const uint8_t *a, size_t n)
{
	uint32_t off = get32(a + 4), nb = (uint32_t)(n - 8) / LK_BLOCK, copy, seq;
	int active, err;

	if (a[0] > 1 || !song_len_ok(n - 8) || off == 0 || off + nb > SPRL_SONG_CAT_USED) {
		return INST_E_ARG;
	}
	err = cat_inactive(st, &copy, &active, &seq);
	if (err) {
		return err;
	}
	if (a[0] != copy) {
		return INST_E_GUARD;
	}
	return put(st, cat_base(copy) + off, a + 8, nb);
}

/* u8 copy, 3 pad, header block: header checked, seq = active + 1, the entries read back
 * (crc, every extent inside the data range), and only then the header written (+ read back).
 */
static int cmd_cat_commit(struct inst *st, const uint8_t *a)
{
	const uint8_t *b0 = a + 4;
	uint32_t copy, seq, end = sprl_song_data_end(st->blocks);
	struct sprl_cat_hdr h;
	int active, err;

	if (a[0] > 1) {
		return INST_E_ARG;
	}
	err = cat_inactive(st, &copy, &active, &seq);
	if (err) {
		return err;
	}
	if (a[0] != copy) {
		return INST_E_GUARD;
	}
	memcpy(&h, b0, sizeof(h));
	if (!sprl_cat_hdr_ok(&h, lk_crc32(b0, offsetof(struct sprl_cat_hdr, hdr_crc)), end) ||
	    (active >= 0 && h.seq != seq + 1)) {
		return INST_E_HEADER;
	}
	/* the new header against the entries now on the card */
	uint32_t nb = (h.count * SPRL_CAT_ENTRY + LK_BLOCK - 1) / LK_BLOCK;

	if (nb && st->io->read(cat_base(copy) + 1, ebuf, nb)) {
		return INST_E_IO;
	}
	if (lk_crc32(ebuf, h.count * SPRL_CAT_ENTRY) != h.entries_crc) {
		return INST_E_HEADER;
	}
	for (uint32_t i = 0; i < h.count; i++) {
		struct sprl_cat_entry e;

		memcpy(&e, ebuf + i * SPRL_CAT_ENTRY, sizeof(e));
		if (!sprl_cat_entry_ok(&e, end)) {
			return INST_E_HEADER;
		}
	}
	err = put(st, cat_base(copy), b0, 1);
	if (err) {
		return err;
	}
	if (st->io->read(cat_base(copy), blk, 1) || memcmp(blk, b0, LK_BLOCK) != 0) {
		return INST_E_IO;
	}
	return INST_OK;
}

/* ---- sp-1ll's jam pool (proto 9, CONTRACTS §12.5) ---- */

#define JP_IDX  2u  /* index copies at pool blocks 2 + 32 * act */
#define JP_DATA 66u /* first jam block */
#define JP_JAMS 256u
#define JP_ENT  64u /* index entry bytes */

/* A pool header block: magic, crc, write pointer past the index, count, index copy. */
static bool jp_hdr_ok(const uint8_t *b)
{
	return !memcmp(b, "SP1LJPL1", 8) && get32(b + 508) == lk_crc32(b, 508) &&
	       get32(b + 12) >= JP_DATA && get32(b + 16) <= JP_JAMS && b[24] < 2;
}

/* CRC-16/CCITT-FALSE, sp-1ll's event-block crc */
static uint16_t crc16(const uint8_t *p, uint32_t n)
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

/* The active catalog's jam pool, the entry sp-1ll takes: the first with the jam flag, inside
 * the data range, past the index. *len = 0: none.
 */
static int jam_pool(struct inst *st, uint32_t *lba, uint32_t *len)
{
	struct sprl_cat_hdr h = {0};
	uint32_t seq, count, end = sprl_song_data_end(st->blocks);
	int active, err = cat_active(st, &active, &seq, &count);
	bool valid = false;

	*lba = *len = 0;
	if (!err && active >= 0) {
		err = cat_copy(st, (uint32_t)active, &h, &valid); /* its entries into ebuf */
	}
	for (uint32_t i = 0; !err && valid && i < h.count; i++) {
		struct sprl_cat_entry e;

		memcpy(&e, ebuf + i * SPRL_CAT_ENTRY, sizeof(e));
		if (sprl_cat_entry_ok(&e, end) && (e.flags & SPRL_CAT_F_JAM) && e.len > JP_DATA + 64) {
			*lba = e.start;
			*len = e.len;
			break;
		}
	}
	return err;
}

/* u8 index copy, 3 pad, the new 512 B pool header. All checks before the one write:
 * the pool (E_GUARD: none, no valid header, not the inactive index copy, the jam not at the
 * free tail or past the pool), the new header the successor of the newest valid one, the new
 * index (crc, the old entries unchanged, the last one = this jam), the jam (header, every
 * event block up to its end) (E_HEADER). Then the header into pool block seq & 1, read back.
 */
static int cmd_jam_commit(struct inst *st, const uint8_t *a)
{
	const uint8_t *nh = a + 4;
	uint32_t pl, plen, oseq = 0, owp = 0, ocount = 0, onext = 0, oact = 0, wp, len, nb, p, k;
	bool any = false;
	int err;

	if (a[0] > 1) {
		return INST_E_ARG;
	}
	err = jam_pool(st, &pl, &plen);
	if (err || !plen) {
		return err ? err : INST_E_GUARD;
	}
	for (uint32_t c = 0; c < 2; c++) { /* the newest valid header copy */
		if (st->io->read(pl + c, blk, 1)) {
			return INST_E_IO;
		}
		if (jp_hdr_ok(blk) && (!any || sprl_cat_newer(get32(blk + 8), oseq))) {
			any = true;
			oseq = get32(blk + 8);
			owp = get32(blk + 12);
			ocount = get32(blk + 16);
			onext = get32(blk + 20);
			oact = blk[24];
		}
	}
	if (!any || a[0] != 1 - oact) {
		return INST_E_GUARD;
	}
	if (!jp_hdr_ok(nh) || get32(nh + 8) != oseq + 1 || get32(nh + 16) != ocount + 1 ||
	    get32(nh + 20) != onext + 1 || nh[24] != a[0]) {
		return INST_E_HEADER;
	}
	wp = get32(nh + 12);
	if (owp >= plen || wp > plen || wp <= owp + 2) {
		return INST_E_GUARD;
	}
	len = wp - owp;
	/* the new index (count <= 256: 32 blocks, ebuf) against the old one, block by block */
	nb = ((ocount + 1) * JP_ENT + LK_BLOCK - 1) / LK_BLOCK;
	if (st->io->read(pl + JP_IDX + 32 * a[0], ebuf, nb)) {
		return INST_E_IO;
	}
	if (lk_crc32(ebuf, (ocount + 1) * JP_ENT) != get32(nh + 28)) {
		return INST_E_HEADER;
	}
	for (uint32_t b = 0; b * LK_BLOCK < ocount * JP_ENT; b++) {
		uint32_t m = ocount * JP_ENT - b * LK_BLOCK;

		if (st->io->read(pl + JP_IDX + 32 * oact + b, blk, 1)) {
			return INST_E_IO;
		}
		if (memcmp(blk, ebuf + b * LK_BLOCK, m < LK_BLOCK ? m : LK_BLOCK) != 0) {
			return INST_E_HEADER;
		}
	}
	const uint8_t *e = ebuf + ocount * JP_ENT;

	if (get32(e + 4) != owp) {
		return INST_E_GUARD; /* a jam written elsewhere than the free tail */
	}
	if (get32(e) != onext || get32(e + 8) != len) {
		return INST_E_HEADER;
	}
	/* the jam: header block, start state, then the event blocks (the audio after each skipped) */
	if (st->io->read(pl + owp, blk, 1)) {
		return INST_E_IO;
	}
	if (memcmp(blk, "SP1LJAM1", 8) || get32(blk + 508) != lk_crc32(blk, 508) ||
	    get32(blk + 12) != onext) {
		return INST_E_HEADER;
	}
	for (p = 2, k = 0; p < len; k++) {
		if (st->io->read(pl + owp + p, blk, 1)) {
			return INST_E_IO;
		}
		uint16_t used = (uint16_t)(blk[6] | blk[7] << 8) & 0x1FFu;

		if ((uint16_t)(blk[0] | blk[1] << 8) != (uint16_t)onext ||
		    (uint16_t)(blk[2] | blk[3] << 8) != (uint16_t)k || used > 504 ||
		    (uint16_t)(blk[4] | blk[5] << 8) != crc16(blk + 8, 504)) {
			return INST_E_HEADER;
		}
		p += 1 + (blk[7] >> 1);
	}
	if (p != len) {
		return INST_E_HEADER;
	}
	err = put(st, pl + (get32(nh + 8) & 1), nh, 1);
	if (err) {
		return err;
	}
	if (st->io->read(pl + (get32(nh + 8) & 1), blk, 1) || memcmp(blk, nh, LK_BLOCK) != 0) {
		return INST_E_IO;
	}
	return INST_OK;
}

/* ---- sp-1ll's app-store window (proto 5, CONTRACTS §11) ---- */

/* nb blocks at block offset off, all inside the 64-block window */
static bool store_args(uint32_t off, uint32_t nb)
{
	return nb != 0 && nb <= INST_READ_MAX && off < SPRL_STORE_BLOCKS &&
	       nb <= SPRL_STORE_BLOCKS - off;
}

/* u32 block offset, u16 count: reads only, inside the window. */
static int cmd_store_read(struct inst *st, const uint8_t *a, uint8_t *out, size_t *olen)
{
	uint32_t off = get32(a), nb = (uint32_t)a[4] | (uint32_t)a[5] << 8;

	if (!store_args(off, nb)) {
		return INST_E_ARG;
	}
	if (st->io->read(inst_store_lba(st->blocks) + off, out, nb)) {
		return INST_E_IO;
	}
	*olen = nb * LK_BLOCK;
	return INST_OK;
}

/* u32 block offset, data: written as sent. The store format (copies, header last) is the
 * host's job, as it is the app's (sprl/store.h): the device only bounds it to the window.
 */
static int cmd_store_write(struct inst *st, const uint8_t *a, size_t n)
{
	uint32_t off = get32(a), nb = (uint32_t)(n - 4) / LK_BLOCK;

	if (!song_len_ok(n - 4) || !store_args(off, nb)) {
		return INST_E_ARG;
	}
	return put(st, inst_store_lba(st->blocks) + off, a + 4, nb);
}

static int song_dispatch(struct inst *st, uint8_t cmd, const uint8_t *a, size_t n, uint8_t *out,
			 size_t *olen)
{
	switch (cmd) {
	case INST_STORE_READ:
		return n == 6 ? cmd_store_read(st, a, out, olen) : INST_E_ARG;
	case INST_STORE_WRITE:
		return n > 4 ? cmd_store_write(st, a, n) : INST_E_ARG;
	case INST_SONG_INFO:
		return n ? INST_E_ARG : cmd_song_info(st, out, olen);
	case INST_SONG_WRITE:
		return n > 4 ? cmd_song_write(st, a, n) : INST_E_ARG;
	case INST_SONG_CRC:
		return n == 8 ? cmd_song_crc(st, a, out, olen) : INST_E_ARG;
	case INST_CAT_WRITE:
		return n > 8 ? cmd_cat_write(st, a, n) : INST_E_ARG;
	case INST_CAT_COMMIT:
		return n == 4 + LK_BLOCK ? cmd_cat_commit(st, a) : INST_E_ARG;
	case INST_JAM_COMMIT:
		return n == 4 + LK_BLOCK ? cmd_jam_commit(st, a) : INST_E_ARG;
	default: /* INST_REGION_READ */
		return n == 6 ? cmd_region_read(st, a, out, olen) : INST_E_ARG;
	}
}

static int dispatch(struct inst *st, uint8_t cmd, const uint8_t *a, size_t n, uint8_t *out,
		    size_t *olen)
{
	uint32_t slot = n >= 4 ? a[0] : 0;
	int err;

	if (cmd == INST_INFO) {
		return n ? INST_E_ARG : cmd_info(st, out, olen);
	}
	if (cmd == INST_STATUS) { /* no card needed, like INFO */
		return n ? INST_E_ARG : cmd_status(st, out, olen);
	}
	if (cmd == INST_STATS) { /* no card needed, like INFO */
		return n == 4 ? cmd_stats(st, a, out, olen) : INST_E_ARG;
	}
	if (cmd < INST_INFO || cmd > INST_JAM_COMMIT) { /* STATS (0x15) answered above */
		return INST_E_CMD;
	}
	if (cmd == INST_EXIT) {
		if (n) {
			return INST_E_ARG;
		}
		st->exit = true;
		return INST_OK;
	}
	if (!st->blocks) {
		return INST_E_NOCARD;
	}
	if (cmd == INST_LIST) {
		return n ? INST_E_ARG : cmd_list(st, out, olen);
	}
	if (cmd == INST_MOD_LIST) {
		return n ? INST_E_ARG : cmd_mod_list(st, out, olen);
	}
	if (cmd >= INST_SONG_INFO) {
		return song_dispatch(st, cmd, a, n, out, olen);
	}
	/* slot commands: u8 slot, 3 pad bytes, ...; mod slots 0..14 */
	bool mod = cmd >= INST_MOD_WRITE;

	if (n < 4 || slot >= (mod ? SPRL_MOD_SLOTS : LK_SLOTS)) {
		return INST_E_ARG;
	}
	switch (cmd) {
	case INST_WRITE:
		return n > 8 ? cmd_write(st, slot, a, n) : INST_E_ARG;
	case INST_MOD_WRITE:
		return n > 8 ? cmd_write(st, MOD_UNIT(slot), a, n) : INST_E_ARG;
	case INST_COMMIT:
		return n == 4 + LK_BLOCK ? cmd_commit(st, slot, a) : INST_E_ARG;
	case INST_MOD_COMMIT:
		return n == 4 + LK_BLOCK ? cmd_mod_commit(st, MOD_UNIT(slot), a) : INST_E_ARG;
	case INST_ERASE:
	case INST_MOD_ERASE:
		if (n != 4) {
			return INST_E_ARG;
		}
		st->open_slot = -1; /* first, like COMMIT: the next WRITE invalidates again */
		return invalidate(st, mod ? MOD_UNIT(slot) : slot);
	default: /* INST_BOOT */
		if (n != 4) {
			return INST_E_ARG;
		}
		err = slot_header(st, slot);
		if (!err) {
			st->reboot = sprl_gpregret2_boot_slot(slot); /* CONTRACTS §2a */
		}
		return err;
	}
}

static uint32_t now(const struct inst *st)
{
	return st->io->clock ? st->io->clock() : 0;
}

size_t inst_handle(struct inst *st, const uint8_t *p, size_t n, uint8_t *r)
{
	size_t len = 0;
	int s;

	r[0] = (uint8_t)((n ? p[0] : 0) | 0x80);
	r[2] = n >= 4 ? p[2] : 0;
	r[3] = n >= 4 ? p[3] : 0;
	uint32_t t0 = now(st);
	bool bad = n < 8 || n > INST_REQ_MAX || p[1] != 0 || get32(p + n - 4) != lk_crc32(p, n - 4);

	st->crc_cyc += now(st) - t0;
	if (bad) {
		s = INST_E_PACKET;
	} else {
		s = dispatch(st, p[0], p + 4, n - 8, r + 4, &len);
	}
	if (s) {
		len = 0;
	}
	r[1] = (uint8_t)s;
	put32(r + 4 + len, lk_crc32(r, 4 + len));
	return 8 + len;
}

/* ---- framing ---- */

#define FRAME_MAX INST_COBS_MAX(INST_REQ_MAX)
static uint8_t frame[FRAME_MAX], pkt[FRAME_MAX], resp[INST_RESP_MAX];

void inst_rx_bytes(struct inst *st, const uint8_t *p, size_t n)
{
	size_t room = FRAME_MAX - st->rx_len, k = n < room ? n : room;

	memcpy(frame + st->rx_len, p, k);
	st->rx_len += k;
	st->rx_overflow |= k < n;
}

size_t inst_rx(struct inst *st, uint8_t byte, uint8_t *out)
{
	size_t n, len;

	if (byte != 0) {
		inst_rx_bytes(st, &byte, 1);
		return 0;
	}
	if (st->rx_len == 0 && !st->rx_overflow) {
		return 0; /* empty frame: resync */
	}
	uint32_t t0 = now(st);

	n = st->rx_overflow ? SIZE_MAX : inst_cobs_decode(frame, st->rx_len, pkt);
	st->decode_cyc += now(st) - t0;
	st->rx_len = 0;
	st->rx_overflow = false;
	/* undecodable or oversize: answered as a bad packet (cmd/seq unknown = 0) */
	len = inst_handle(st, pkt, n == SIZE_MAX ? 0 : n, resp);
	return inst_cobs_encode(resp, len, out);
}
