/*
 * sp-1ll jam renderer: the engine re-performs a jam (CONTRACTS §12.5) off the device, from a
 * card it reads through sp1ll_card_read (the CLI: a card image; the studio: blocks it read over
 * USB). One build for the host and for wasm32 (freestanding: no libc but mem*, below).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include "engine.h"
#include "render.h"
#include "tune.h"

static struct eng E;
static struct {
	uint32_t lba, n;
	uint8_t *dst;
	bool busy;
} rq;
static uint8_t st[512], ev[512];
static struct eng_item item;
static uint32_t id, k, p, nev, off, cnt, blocks, after;
static int err;
static bool seen;
static struct adpcm_enc enc; /* the replay's output through the master record's encoder */
static uint8_t eblk[ADPCM_BLOCK], edone[ADPCM_BLOCK];
static bool ehave;

static uint32_t le32(const uint8_t *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void p_read(void *ctx, uint32_t lba, uint32_t n, uint8_t *dst)
{
	(void)ctx;
	rq.lba = lba;
	rq.n = n;
	rq.dst = dst;
	rq.busy = true;
}

static void p_playing(void *ctx, bool on)
{
	(void)ctx;
	(void)on;
}

static void p_off(void *ctx)
{
	(void)ctx;
}

int sp1ll_render_begin(uint32_t lba, uint32_t len)
{
	struct eng_cfg c;
	struct sp1ll_tune t;

	sp1ll_tune_default(&t);
	eng_cfg_default(&c);
	sp1ll_tune_cfg(&t, &c);
	c.pair_blocks = 25; /* CONFIG_SPRL_RESTART_PAIR_MS 50 */
	eng_init(&E, &c, &(struct eng_port){.read = p_read, .playing = p_playing, .poweroff = p_off});
	E.jam.blk = st;
	memset(&rq, 0, sizeof(rq));
	k = off = cnt = blocks = after = 0;
	p = 2;
	seen = ehave = false;
	enc = (struct adpcm_enc){0};
	err = 0;
	if (len < 2 || sp1ll_card_read(lba, 1, ev) || memcmp(ev, "SP1LJAM1", 8) ||
	    le32(ev + 508) != eng_crc32(ev, 508)) {
		return err = -1;
	}
	id = le32(ev + 12);
	nev = len;
	item = (struct eng_item){.lba = lba, .blocks = len, .kind = ENG_IT_JAM};
	eng_set_list(&E, &item, 1, 0);
	return eng_jam_take(&E, 0) ? 0 : (err = -2);
}

/* The next event block's payload into ev (a bad or missing block ends the log there); the
 * master record's audio blocks after a log block (its head's bits 9-15) are stepped over.
 */
static void log_feed(void)
{
	while (E.jam.mode == ENG_JAM_FILL || E.jam.mode == ENG_JAM_PLAY) {
		if (off < cnt) {
			uint32_t n = eng_jam_put(&E, ev + 8 + off, cnt - off);

			off += n;
			if (!n) {
				return;
			}
			continue;
		}
		if (E.jam.eof) {
			return;
		}
		if (p >= nev || sp1ll_card_read(item.lba + p, 1, ev) ||
		    (uint16_t)(ev[0] | ev[1] << 8) != (uint16_t)id ||
		    (uint16_t)(ev[2] | ev[3] << 8) != (uint16_t)k ||
		    (uint16_t)(ev[4] | ev[5] << 8) != eng_crc16(ev + 8, 504) ||
		    ((ev[6] | ev[7] << 8) & 0x1FF) > 504) {
			E.jam.eof = true;
			return;
		}
		cnt = (ev[6] | ev[7] << 8) & 0x1FFu;
		off = 0;
		k++;
		p += 1u + (ev[7] >> 1);
	}
}

static void sp1ll_render_enc_frame(int16_t l, int16_t r);

int sp1ll_render_step(int16_t *out)
{
	if (err) {
		return err;
	}
	if (rq.busy) { /* the read is served at once: the replay's timing is the log's */
		rq.busy = false;
		int ok = sp1ll_card_read(rq.lba, rq.n, rq.dst) == 0;

		(void)eng_post_io(&E, (struct eng_ev){.type = ENG_EV_READ, .v = (uint16_t)ok});
	}
	log_feed();
	eng_render(&E, out);
	blocks++;
	seen |= E.jam.mode >= ENG_JAM_LOAD;
	after += seen && E.jam.mode == ENG_JAM_IDLE; /* ended: 100 ms of the tail */
	ehave = false;
	/* the replay's blocks (the recording's) through the device's encoder; the last block
	 * padded with silence when it ends
	 */
	for (int i = 0; E.jam.mode == ENG_JAM_PLAY && i < ENG_BLOCK; i++) {
		sp1ll_render_enc_frame(out[2 * i], out[2 * i + 1]);
	}
	while (after == 1 && enc.k) {
		sp1ll_render_enc_frame(0, 0);
	}
	return after >= 50 ? 1 : blocks > 1u << 22 ? -3 : 0;
}

static void sp1ll_render_enc_frame(int16_t l, int16_t r)
{
	if (adpcm_enc_frame(&enc, eblk, l, r)) {
		memcpy(edone, eblk, ADPCM_BLOCK);
		ehave = true;
	}
}

const uint8_t *sp1ll_render_adpcm(void)
{
	return ehave ? edone : 0;
}

void sp1ll_render_stats(uint32_t s[8])
{
	s[0] = E.jam.ck;
	s[1] = E.jam.ck_bad;
	s[2] = E.jam.first_bad;
	s[3] = E.jam.snap_bad;
	s[4] = E.jam.late;
	s[5] = E.underruns;
	s[6] = blocks;
	s[7] = id;
}

#ifdef __wasm__
/* freestanding, built with bulk memory: these lower to memory.copy / memory.fill */
void *memcpy(void *d, const void *s, size_t n)
{
	return __builtin_memmove(d, s, n);
}

void *memmove(void *d, const void *s, size_t n)
{
	return __builtin_memmove(d, s, n);
}

void *memset(void *d, int c, size_t n)
{
	return __builtin_memset(d, c, n);
}

int memcmp(const void *x, const void *y, size_t n)
{
	const unsigned char *a = x, *b = y;

	for (; n; n--, a++, b++) {
		if (*a != *b) {
			return *a - *b;
		}
	}
	return 0;
}

/* the studio's entry points: a block buffer and one output block in wasm memory */
static int16_t wout[ENG_BLOCK * 2];

int16_t *sp1ll_render_out(void)
{
	return wout;
}

int sp1ll_render_next(void)
{
	return sp1ll_render_step(wout);
}

static uint32_t wstats[8];

uint32_t *sp1ll_render_stat(void)
{
	sp1ll_render_stats(wstats);
	return wstats;
}
#endif
