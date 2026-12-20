/*
 * sp-1ll jam renderer: the engine re-performs a jam (CONTRACTS §12.5) off the device, from a
 * card it reads through sp1ll_card_read (the CLI: a card image; the studio: blocks it read over
 * USB). One build for the host and for wasm32 (freestanding: no libc but mem*, below).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include "engine.h"
#include "fx.h"
#include "render.h"
#include "tune.h"

/* All of the render's state in one place: a snapshot is a copy of it (the studio's scrub) */
static struct {
	struct eng E;
	struct {
		uint32_t lba, n;
		uint8_t *dst;
		bool busy;
	} rq;
	uint8_t st[512], ev[512], ost[512];
	struct eng_item item;
	uint32_t id, k, p, nev, off, cnt, blocks, after;
	int err;
	bool seen, ostv;
	struct adpcm_enc enc; /* the replay's output through the master record's encoder */
	uint8_t eblk[ADPCM_BLOCK], edone[ADPCM_BLOCK];
	bool ehave;
	struct sp1ll_clock clk;
} R;

static uint32_t le32(const uint8_t *b)
{
	return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
}

static void p_read(void *ctx, uint32_t lba, uint32_t n, uint8_t *dst)
{
	(void)ctx;
	R.rq.lba = lba;
	R.rq.n = n;
	R.rq.dst = dst;
	R.rq.busy = true;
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
	eng_init(&R.E, &c, &(struct eng_port){.read = p_read, .playing = p_playing, .poweroff = p_off});
	R.E.jam.blk = R.st;
	memset(&R.rq, 0, sizeof(R.rq));
	R.k = R.off = R.cnt = R.blocks = R.after = 0;
	R.p = 2;
	R.seen = R.ehave = R.ostv = false;
	R.enc = (struct adpcm_enc){0};
	R.err = 0;
	if (len < 2 || sp1ll_card_read(lba, 1, R.ev) || memcmp(R.ev, "SP1LJAM1", 8) ||
	    le32(R.ev + 508) != eng_crc32(R.ev, 508)) {
		return R.err = -1;
	}
	R.id = le32(R.ev + 12);
	R.nev = len;
	R.item = (struct eng_item){.lba = lba, .blocks = len, .kind = ENG_IT_JAM};
	eng_set_list(&R.E, &R.item, 1, 0);
	return eng_jam_take(&R.E, 0) ? 0 : (R.err = -2);
}

int sp1ll_render_rerec(void)
{
	R.E.jam.room = true;
	eng_jam_arm(&R.E); /* armed with the jam cued: its take is an overdub */
	return R.E.jam.mode == ENG_JAM_ARMED ? 0 : (R.err = -4);
}

uint32_t sp1ll_render_log(uint8_t *dst, uint32_t max)
{
	return R.E.jam.od ? eng_jam_get(&R.E, dst, max) : 0;
}

const uint8_t *sp1ll_render_ost(void)
{
	return R.ostv ? R.ost : 0;
}

const struct sp1ll_clock *sp1ll_render_clock(void)
{
	return &R.clk;
}

void *sp1ll_render_state(uint32_t *size)
{
	*size = sizeof(R);
	return &R;
}

/* The next event block's payload into ev (a bad or missing block ends the log there); the
 * master record's audio blocks after a log block (its head's bits 9-15) are stepped over.
 */
static void log_feed(void)
{
	while (R.E.jam.mode == ENG_JAM_FILL || R.E.jam.mode == ENG_JAM_PLAY) {
		if (R.off < R.cnt) {
			uint32_t n = eng_jam_put(&R.E, R.ev + 8 + R.off, R.cnt - R.off);

			R.off += n;
			if (!n) {
				return;
			}
			continue;
		}
		if (R.E.jam.eof) {
			return;
		}
		if (R.p >= R.nev || sp1ll_card_read(R.item.lba + R.p, 1, R.ev) ||
		    (uint16_t)(R.ev[0] | R.ev[1] << 8) != (uint16_t)R.id ||
		    (uint16_t)(R.ev[2] | R.ev[3] << 8) != (uint16_t)R.k ||
		    (uint16_t)(R.ev[4] | R.ev[5] << 8) != eng_crc16(R.ev + 8, 504) ||
		    ((R.ev[6] | R.ev[7] << 8) & 0x1FF) > 504) {
			R.E.jam.eof = true;
			return;
		}
		R.cnt = (R.ev[6] | R.ev[7] << 8) & 0x1FFu;
		R.off = 0;
		R.k++;
		R.p += 1u + (R.ev[7] >> 1);
	}
}

static void sp1ll_render_enc_frame(int16_t l, int16_t r);

int sp1ll_render_step(int16_t *out)
{
	if (R.err) {
		return R.err;
	}
	if (R.rq.busy) { /* the read is served at once: the replay's timing is the log's */
		R.rq.busy = false;
		int ok = sp1ll_card_read(R.rq.lba, R.rq.n, R.rq.dst) == 0;

		(void)eng_post_io(&R.E, (struct eng_ev){.type = ENG_EV_READ, .v = (uint16_t)ok});
	}
	log_feed();
	if (R.E.jam.mode == ENG_JAM_RECEND) {
		R.E.jam.done = true; /* a re-record: its log drained (sp1ll_render_log) after each step */
	}
	R.clk = (struct sp1ll_clock){.M = R.E.M, .g0_q = R.E.g0_q, .beat_q = R.E.beat_q, .at = R.E.jam.at,
				     .mode = R.E.jam.mode, .bpb = R.E.bpb, .playing = R.E.playing,
				     .g0_k = R.E.g0_k};
	eng_render(&R.E, out);
	if (R.E.jam.od && R.E.jam.mode >= ENG_JAM_FILL && !R.ostv) {
		memcpy(R.ost, eng_jam_odblk(&R.E), 512); /* the new log's start state (the recall's) */
		R.ostv = true;
	}
	R.blocks++;
	R.seen |= R.E.jam.mode >= ENG_JAM_LOAD;
	R.after += R.seen && R.E.jam.mode == ENG_JAM_IDLE; /* ended: 100 ms of the tail */
	R.ehave = false;
	/* the replay's blocks (the recording's) through the device's encoder; the last block
	 * padded with silence when it ends
	 */
	for (int i = 0; R.E.jam.mode == ENG_JAM_PLAY && i < ENG_BLOCK; i++) {
		sp1ll_render_enc_frame(out[2 * i], out[2 * i + 1]);
	}
	while (R.after == 1 && R.enc.k) {
		sp1ll_render_enc_frame(0, 0);
	}
	return R.after >= 50 ? 1 : R.blocks > 1u << 22 ? -3 : 0;
}

static void sp1ll_render_enc_frame(int16_t l, int16_t r)
{
	if (adpcm_enc_frame(&R.enc, R.eblk, l, r)) {
		memcpy(R.edone, R.eblk, ADPCM_BLOCK);
		R.ehave = true;
	}
}

const uint8_t *sp1ll_render_adpcm(void)
{
	return R.ehave ? R.edone : 0;
}

void sp1ll_render_stats(uint32_t s[8])
{
	s[0] = R.E.jam.ck;
	s[1] = R.E.jam.ck_bad;
	s[2] = R.E.jam.first_bad;
	s[3] = R.E.jam.snap_bad;
	s[4] = R.E.jam.late;
	s[5] = R.E.underruns;
	s[6] = R.blocks;
	s[7] = R.id;
}

/* ---- bake: a static chain node run over a stem's PCM before upload (the studio's bake) -------
 * The node as the engine runs it (engine.c fx_set / fx_run, engaged, the same seeds), block by
 * block at the song's engine rate (hs 1: 24 kHz). Static types only: filter without LFO, color,
 * space without chances, auto-wah as a follower, whammy; not granular (its window and chances).
 * ponytail: the knob mapping mirrors fx_set by hand; keep the two in step.
 */
static struct {
	uint8_t type, p[9];
	union {
		struct fx_filter f;
		struct fx_color c;
		struct fx_spring s;
		struct fx_wah w;
		struct fx_shift h;
	} u;
	int16_t buf[2 * SP1LL_BAKE_N];
} B;

uint8_t *sp1ll_bake_par(void)
{
	return B.p;
}

int16_t *sp1ll_bake_buf(void)
{
	return B.buf;
}

int sp1ll_bake_begin(int type, int hs)
{
	const uint8_t *p = B.p;

	if ((type == SP1LL_BAKE_FILTER && p[2]) || (type == SP1LL_BAKE_SPACE && (p[6] || p[7])) ||
	    (type == SP1LL_BAKE_WAH && p[3] >= 128) || type < SP1LL_BAKE_FILTER || type > SP1LL_BAKE_WHAMMY ||
	    type == SP1LL_BAKE_GRAIN) {
		return -1;
	}
	B.type = (uint8_t)type;
	fx_hs = (uint8_t)(hs ? 1 : 0);
	switch (type) {
	case SP1LL_BAKE_FILTER:
		fx_filter_init(&B.u.f);
		break;
	case SP1LL_BAKE_COLOR:
		fx_color_init(&B.u.c, 0x9E3779B9u);
		break;
	case SP1LL_BAKE_SPACE:
		fx_spring_init(&B.u.s, 0x85EBCA6Bu, 0xC2B2AE35u);
		break;
	case SP1LL_BAKE_WAH:
		fx_wah_init(&B.u.w);
		break;
	default:
		fx_shift_init(&B.u.h);
		break;
	}
	return 0;
}

static void bake_block(float *l, float *r, int n)
{
	float k[9];

	for (int i = 0; i < 9; i++) {
		k[i] = (float)B.p[i] / 255.0f;
	}
	switch (B.type) {
	case SP1LL_BAKE_FILTER: {
		struct fx_filter *f = &B.u.f;
		int mode = (int)(k[4] * 255.0f + 0.5f);

		f->f1 = k[0];
		f->f2 = k[1];
		f->lfo_d = k[2];
		f->lfo_r = k[3];
		f->mode = (uint8_t)(mode > FX_MIDS ? FX_LPHP : mode);
		f->sw = k[5];
		f->mix = k[8];
		f->dj = 0.0f;
		fx_filter_set(f, 0.0f, 1.0f);
		if (!fx_filter_quiet(f)) {
			fx_filter_run(f, l, r, n);
		}
		break;
	}
	case SP1LL_BAKE_COLOR:
		B.u.c.drive = k[0];
		B.u.c.wow = k[1];
		B.u.c.crush = k[2];
		B.u.c.tone = k[3];
		B.u.c.mix = k[8];
		fx_color_set(&B.u.c, 1.0f);
		fx_color_run(&B.u.c, l, r, n);
		break;
	case SP1LL_BAKE_SPACE:
		B.u.s.decay = k[0];
		B.u.s.tone = k[1];
		B.u.s.disp = k[2];
		B.u.s.drip = k[3];
		B.u.s.mix = k[8];
		B.u.s.wet_only = false;
		fx_spring_set(&B.u.s, 1.0f);
		fx_spring_run(&B.u.s, l, r, n);
		break;
	case SP1LL_BAKE_WAH:
		B.u.w.sens = k[0];
		B.u.w.range = k[1];
		B.u.w.q = k[2];
		B.u.w.mode = k[3];
		B.u.w.mix = k[8];
		fx_wah_set(&B.u.w, 0.0f, 1.0f);
		fx_wah_run(&B.u.w, l, r, n);
		break;
	default:
		B.u.h.bend = k[0];
		B.u.h.glide = k[1];
		B.u.h.iv2 = k[2];
		B.u.h.mix = k[3];
		fx_shift_set(&B.u.h, 1.0f);
		fx_shift_run(&B.u.h, l, r, n);
		break;
	}
}

/* n frames (<= SP1LL_BAKE_N) of sp1ll_bake_buf in place, in engine blocks (96 >> hs frames). */
void sp1ll_bake_run(int n)
{
	float l[ENG_BLOCK], r[ENG_BLOCK];
	int nb = ENG_BLOCK >> fx_hs;

	for (int o = 0; o < n; o += nb) {
		int m = n - o < nb ? n - o : nb;

		for (int i = 0; i < m; i++) {
			l[i] = (float)B.buf[2 * (o + i)];
			r[i] = (float)B.buf[2 * (o + i) + 1];
		}
		bake_block(l, r, m);
		for (int i = 0; i < m; i++) {
			float a = l[i] < 0.0f ? l[i] - 0.5f : l[i] + 0.5f, b = r[i] < 0.0f ? r[i] - 0.5f : r[i] + 0.5f;

			B.buf[2 * (o + i)] = (int16_t)(a > 32767.0f ? 32767 : a < -32768.0f ? -32768 : (int)a);
			B.buf[2 * (o + i) + 1] = (int16_t)(b > 32767.0f ? 32767 : b < -32768.0f ? -32768 : (int)b);
		}
	}
	fx_hs = 0;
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

static uint8_t wlog[512];

uint8_t *sp1ll_render_logbuf(void)
{
	return wlog;
}

uint32_t sp1ll_render_drain(void)
{
	return sp1ll_render_log(wlog, sizeof(wlog));
}

static uint32_t wsize;

void *sp1ll_render_snap(void)
{
	return sp1ll_render_state(&wsize);
}

uint32_t sp1ll_render_size(void)
{
	(void)sp1ll_render_state(&wsize);
	return wsize;
}

float *sp1ll_render_taps(void)
{
	return &eng_tap[0][0][0];
}
#endif
