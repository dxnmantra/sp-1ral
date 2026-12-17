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

bool inst_write_ok(uint32_t cap, uint32_t lba, uint32_t n)
{
	if (cap <= 2u * LK_LIB_BLOCKS || n == 0) {
		return false;
	}
	uint32_t lo = inst_slot_lba(cap, 0);                /* lib_start */
	uint32_t hi = lo + LK_SLOTS * LK_SLOT_BLOCKS;       /* lib_start + 64 MiB = cap */

	return hi <= cap && lba >= lo && lba < hi && n <= hi - lba;
}

/* The only call of io->write in the installer: every eMMC write passes the guard. */
static int put(struct inst *st, uint32_t lba, const uint8_t *buf, uint32_t nb)
{
	if (!inst_write_ok(st->blocks, lba, nb)) {
		return INST_E_GUARD;
	}
	return st->io->write(lba, buf, nb) ? INST_E_IO : INST_OK;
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

static int slot_header(struct inst *st, uint32_t slot)
{
	if (st->io->read(inst_slot_lba(st->blocks, slot), blk, 1)) {
		return INST_E_IO;
	}
	memcpy(&hdr, blk, sizeof(hdr));
	return lk_header_ok(&hdr) ? INST_OK : INST_E_EMPTY;
}

/* Block 0 <- zeros, then read back: the command fails unless the header no longer
 * passes, so a dropped write never leaves the old header valid.
 */
static int invalidate(struct inst *st, uint32_t slot)
{
	int err;

	memset(blk, 0, sizeof(blk));
	err = put(st, inst_slot_lba(st->blocks, slot), blk, 1);
	if (err) {
		return err;
	}
	return slot_header(st, slot) == INST_E_EMPTY ? INST_OK : INST_E_IO;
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

/* Body first: the slot's header is invalidated before its first body write, and only
 * COMMIT writes a valid one, so a half-written slot is never valid.
 */
static int cmd_write(struct inst *st, uint32_t slot, const uint8_t *a, size_t n)
{
	uint32_t off = get32(a + 4), len = (uint32_t)n - 8, nb = (len + LK_BLOCK - 1) / LK_BLOCK;
	int err;

	if (len == 0 || len > INST_MAX_DATA || off % LK_BLOCK || off < LK_BLOCK ||
	    off > INST_SLOT_BYTES || nb * LK_BLOCK > INST_SLOT_BYTES - off) {
		return INST_E_ARG;
	}
	if (st->open_slot != (int)slot) {
		err = invalidate(st, slot);
		if (err) {
			return err;
		}
		st->open_slot = (int)slot;
	}
	memcpy(wbuf, a + 8, len);
	memset(wbuf + len, 0xFF, nb * LK_BLOCK - len); /* tail of the last block */
	return put(st, inst_slot_lba(st->blocks, slot) + off / LK_BLOCK, wbuf, nb);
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
	int err;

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
	/* From here on the header may be on the card whatever the result (a write that
	 * lands but reports an error), so the next WRITE must invalidate again.
	 */
	st->open_slot = -1;
	err = put(st, lba, b0, 1);
	if (err) {
		return err;
	}
	if (st->io->read(lba, blk, 1) || memcmp(blk, b0, LK_BLOCK) != 0) {
		return INST_E_IO;
	}
	return INST_OK;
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
	if (cmd < INST_INFO || cmd > INST_EXIT) {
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
	/* slot commands: u8 slot, 3 pad bytes, ... */
	if (n < 4 || slot >= LK_SLOTS) {
		return INST_E_ARG;
	}
	switch (cmd) {
	case INST_WRITE:
		return n > 8 ? cmd_write(st, slot, a, n) : INST_E_ARG;
	case INST_COMMIT:
		return n == 4 + LK_BLOCK ? cmd_commit(st, slot, a) : INST_E_ARG;
	case INST_ERASE:
		if (n != 4) {
			return INST_E_ARG;
		}
		st->open_slot = -1; /* first, like COMMIT: the next WRITE invalidates again */
		return invalidate(st, slot);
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

size_t inst_handle(struct inst *st, const uint8_t *p, size_t n, uint8_t *r)
{
	size_t len = 0;
	int s;

	r[0] = (uint8_t)((n ? p[0] : 0) | 0x80);
	r[2] = n >= 4 ? p[2] : 0;
	r[3] = n >= 4 ? p[3] : 0;
	if (n < 8 || n > INST_REQ_MAX || p[1] != 0 || get32(p + n - 4) != lk_crc32(p, n - 4)) {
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

size_t inst_rx(struct inst *st, uint8_t byte, uint8_t *out)
{
	size_t n, len;

	if (byte != 0) {
		if (st->rx_len < FRAME_MAX) {
			frame[st->rx_len++] = byte;
		} else {
			st->rx_overflow = true;
		}
		return 0;
	}
	if (st->rx_len == 0 && !st->rx_overflow) {
		return 0; /* empty frame: resync */
	}
	n = st->rx_overflow ? SIZE_MAX : inst_cobs_decode(frame, st->rx_len, pkt);
	st->rx_len = 0;
	st->rx_overflow = false;
	/* undecodable or oversize: answered as a bad packet (cmd/seq unknown = 0) */
	len = inst_handle(st, pkt, n == SIZE_MAX ? 0 : n, resp);
	return inst_cobs_encode(resp, len, out);
}
