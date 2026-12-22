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
#include "wash.h"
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
 * space, auto-wah as a follower, whammy; not granular (its window and chances).
 * ponytail: the knob mapping mirrors fx_set by hand; keep the two in step.
 */
static struct {
	uint8_t type, p[9];
	union {
		struct fx_filter f;
		struct fx_color c;
		struct fx_verb s;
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

	if ((type == SP1LL_BAKE_FILTER && p[2]) ||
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
		fx_verb_init(&B.u.s);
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
		B.u.s.smear = k[2];
		B.u.s.time = k[3];
		B.u.s.mix = k[8];
		B.u.s.wet_only = false;
		fx_verb_set(&B.u.s, 1.0f);
		fx_verb_run(&B.u.s, l, r, n);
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

/* ---- the wash (render.h) ---- */
#define WASH_MEMN 262144u /* frames: the oldest tap is 5.3 s back at 48 kHz */
/* A level's memory (wash.h WASH_MEM): beside the song now, three earlier moments of it (1.9 s,
 * 3.7 s and 5.3 s back), each at the knob's share, the sum's power kept.
 */
static const float wash_tap[3] = {1.9f, 3.7f, 5.3f};

static struct {
	uint8_t par[SP1LL_WASH_PAR], hs, key;
	struct wash_lv lv[SP1LL_WASH_STEMS][WASH_LEVELS];
	struct fx_verb s;
	struct fx_color c;
	struct fx_bank b;
	int16_t in[SP1LL_WASH_STEMS][2 * SP1LL_WASH_N], rest[2 * SP1LL_WASH_N], out[2 * SP1LL_WASH_N];
	int16_t bake[WASH_LEVELS][2 * SP1LL_WASH_N];
	float lc[SP1LL_WASH_STEMS][2][4]; /* the cut's high-pass: a channel's two stages, each its last input and output */
	float cz[SP1LL_WASH_STEMS][2][SP1LL_WASH_CUT_PTS - 1][2]; /* the cut's shelves: a channel's, two numbers each */
	float cut[SP1LL_WASH_CUT_F]; /* the cut's filter (sp1ll_wash_cut), for cutb at hs */
	uint8_t cutb[2 + 3 * SP1LL_WASH_CUT_PTS], cuths;
	int16_t mem[SP1LL_WASH_STEMS][2 * WASH_MEMN]; /* the memory: what the grains got, the last 5.5 s of it */
	uint32_t mw;
} W;

uint8_t *sp1ll_wash_par(void)
{
	return W.par;
}

int16_t *sp1ll_wash_in(void)
{
	return W.in[0];
}

int16_t *sp1ll_wash_stem(int s)
{
	return W.in[s < 0 || s >= SP1LL_WASH_STEMS ? 0 : s];
}

int16_t *sp1ll_wash_rest(void)
{
	return W.rest;
}

int16_t *sp1ll_wash_out(void)
{
	return W.out;
}

int16_t *sp1ll_wash_bake(int k)
{
	return W.bake[k < 0 || k >= WASH_LEVELS ? 0 : k];
}

void sp1ll_wash_begin(int hs)
{
	W.hs = (uint8_t)(hs ? 1 : 0);
	W.key = 0xFF;
	fx_hs = W.hs;
	for (int s = 0; s < SP1LL_WASH_STEMS; s++) {
		for (uint32_t k = 0; k < WASH_LEVELS; k++) {
			wash_lv_init(&W.lv[s][k], k); /* (a level's grains fall alike on every stem) */
		}
	}
	fx_verb_init(&W.s);
	fx_color_init(&W.c, 0x9E3779B9u);
	fx_bank_init(&W.b);
	memset(W.lc, 0, sizeof(W.lc));
	memset(W.cz, 0, sizeof(W.cz));
	W.cuths = 0xFF; /* (designed at the first run) */
	memset(W.mem, 0, sizeof(W.mem));
	W.mw = 0;
	fx_hs = 0;
}

void sp1ll_wash_at(uint32_t blocks)
{
	for (int s = 0; s < SP1LL_WASH_STEMS; s++) {
		for (uint32_t k = 0; k < WASH_LEVELS; k++) {
			wash_lv_at(&W.lv[s][k], W.par + 8 + WASH_REC * k, blocks);
		}
	}
}

/* ---- the cut curve (render.h) ---- */
static float cut_hz(const uint8_t *q, int i)
{
	return 20.0f * fx_exp2(9.9657843f * (float)(q[2 + 3 * i] | q[3 + 3 * i] << 8) * (1.0f / 65535.0f));
}

static float cut_db(const uint8_t *q, int i)
{
	return -48.0f * (float)q[4 + 3 * i] * (1.0f / 255.0f);
}

/* A shelf: 1 below f0, d dB above it, slope S (1: as steep as it goes without a bump), by the
 * bilinear transform of A (A s^2 + (sqrt A / Q) s + 1) / (s^2 + (sqrt A / Q) s + A), A = 10 ^
 * (d / 40), 1 / Q = sqrt((A + 1 / A)(1 / S - 1) + 2), in k = tan(pi f0 / fs).
 */
static void cut_shelf(float *c, float k, float d, float S)
{
	float A = fx_exp2(d * (3.3219281f / 40.0f)), rA = fx_exp2(d * (3.3219281f / 80.0f));
	float q = rA * fx_pow((A + 1.0f / A) * (1.0f / S - 1.0f) + 2.0f, 0.5f) * k, k2 = k * k;
	float a0 = 1.0f + q + A * k2, n = 1.0f / a0;

	c[0] = A * (A + q + k2) * n;
	c[1] = 2.0f * A * (k2 - A) * n;
	c[2] = A * (A - q + k2) * n;
	c[3] = 2.0f * (A * k2 - 1.0f) * n;
	c[4] = (1.0f - q + A * k2) * n;
}

static void cut_design(const uint8_t *q, float fs, float *v)
{
	int n = q[0] > SP1LL_WASH_CUT_PTS ? SP1LL_WASH_CUT_PTS : q[0], first = 0, shelves = 0;
	const float top = 0.45f * fs; /* (a frequency past what the rate holds: designed there) */

	memset(v, 0, sizeof(float) * SP1LL_WASH_CUT_F);
	v[0] = 1.0f;
	if (n < 2) {
		return;
	}
	if (q[4] == 255) { /* the first point on the floor: the high-pass, at the second point */
		float f = cut_hz(q, 1), k = fx_tan(3.1415927f * (f < top ? f : top) / fs);

		v[1] = 1.0f / (1.0f + k);
		v[2] = (1.0f - k) * v[1];
		first = 1;
	}
	v[0] = fx_exp2(cut_db(q, first) * (3.3219281f / 20.0f));
	for (int i = first; i + 1 < n; i++) {
		float d = cut_db(q, i + 1) - cut_db(q, i), ad = d < 0.0f ? -d : d;
		float lo = fx_log2(cut_hz(q, i)), oct = fx_log2(cut_hz(q, i + 1)) - lo;

		if (ad < 0.01f) {
			continue;
		}
		oct = oct < 0.05f ? 0.05f : oct;
		/* a shelf's slope half way is S x 12 (G - 1) / (G + 1) dB an octave, G = 10 ^ (|d| / 20) */
		float G = fx_exp2(ad * (3.3219281f / 20.0f)), span = ad / oct / (12.0f * (G - 1.0f) / (G + 1.0f));
		float S = q[1] == 0 ? 1.0f : q[1] == 1 ? span : 1.6f * span, f = fx_exp2(lo + 0.5f * oct);

		S = S > 1.0f ? 1.0f : S < 0.02f ? 0.02f : S;
		cut_shelf(v + 4 + 5 * shelves++, fx_tan(3.1415927f * (f < top ? f : top) / fs), d, S);
	}
	v[3] = (float)shelves;
}

const float *sp1ll_wash_cut(int hs)
{
	uint8_t h = (uint8_t)(hs ? 1 : 0);

	if (h != W.cuths || memcmp(W.cutb, W.par + SP1LL_WASH_CUT, sizeof(W.cutb))) {
		W.cuths = h;
		memcpy(W.cutb, W.par + SP1LL_WASH_CUT, sizeof(W.cutb));
		cut_design(W.cutb, (float)(48000 >> h), W.cut);
	}
	return W.cut;
}

/* Stem s's channel c through the cut, in place. */
static void cut_run(const float *v, int s, int c, float *x, int nb)
{
	float *z = W.lc[s][c], a = v[1], b = v[2], g = v[0];
	int shelves = (int)v[3];

	for (int i = 0; i < nb && a > 0.0f; i++) {
		float y = a * (x[i] - z[0]) + b * z[1];

		z[0] = x[i];
		z[1] = y;
		x[i] = a * (y - z[2]) + b * z[3];
		z[2] = y;
		z[3] = x[i];
	}
	for (int j = 0; j < shelves; j++) {
		const float *k = v + 4 + 5 * j;
		float *t = W.cz[s][c][j];

		for (int i = 0; i < nb; i++) {
			float y = k[0] * x[i] + t[0];

			t[0] = k[1] * x[i] - k[3] * y + t[1];
			t[1] = k[2] * x[i] - k[4] * y;
			x[i] = y;
		}
	}
	for (int i = 0; i < nb && g != 1.0f; i++) {
		x[i] *= g;
	}
}

static int16_t wash_i16(float v)
{
	float a = v < 0.0f ? v - 0.5f : v + 0.5f;

	return (int16_t)(a != a ? 0 : a > 32767.0f ? 32767 : a < -32768.0f ? -32768 : (int)a);
}

/* The player's last step is the device's master: the sum (int16 scale, a whole number as a sum
 * of tracks is one, and not clipped) at the gain of the volume a start has, through the master's
 * soft limiter (engine.h), to the output as the engine's mix rounds it. So the audition's peaks
 * are the device's at its default volume, not an int16's.
 */
static int16_t wash_master16(float v)
{
	const float vol = (float)ENG_MVOL_DEF / (float)ENG_MVOL_STEPS;
	const float most = 64.0f * 32768.0f; /* (far past anything a mix holds: an infinite sum stays a number) */

	if (v != v) {
		return 0;
	}
	v = v > most ? most : v < -most ? -most : v;
	float x = (float)(int)(v < 0.0f ? v - 0.5f : v + 0.5f) * (vol * vol * (1.0f / 32768.0f));

	eng_soft_limit(&x);
	x *= 32767.0f;
	return (int16_t)(x < 0.0f ? x - 0.5f : x + 0.5f);
}

void sp1ll_wash_cut_run(int n)
{
	const float *cut = sp1ll_wash_cut(W.hs);
	float x[2][SP1LL_WASH_N];

	n = n < 0 ? 0 : n > SP1LL_WASH_N ? SP1LL_WASH_N : n;
	for (int i = 0; i < 2 * n; i++) {
		x[i & 1][i >> 1] = (float)W.in[0][i];
	}
	cut_run(cut, 0, 0, x[0], n);
	cut_run(cut, 0, 1, x[1], n);
	for (int i = 0; i < 2 * n; i++) {
		W.in[0][i] = wash_i16(x[i & 1][i >> 1]);
	}
}

static void wash_block(int o, int nb)
{
	const uint8_t *p = W.par, *sp = p + 136, *co = p + 144, *ri = p + 152;
	const float u = 1.0f / 255.0f;
	int n = p[0] < 1 ? 1 : p[0] > WASH_LEVELS ? WASH_LEVELS : p[0];
	int ns = p[5] < 1 ? 1 : p[5] > SP1LL_WASH_STEMS ? SP1LL_WASH_STEMS : p[5];
	float il[96], ir[96], l[96], r[96], bl[WASH_LEVELS + 1][96], br[WASH_LEVELS + 1][96], ga, gb;
	int lo = wash_xf((float)p[1] * u, n, &ga, &gb), hi = lo < n ? lo + 1 : lo;
	bool only = p[4] & 1u; /* the audition's "wash only": no dry part (the stems' dry shares, the rest) */
	const float *cut = sp1ll_wash_cut(W.hs);

	memset(bl, 0, sizeof(bl));
	memset(br, 0, sizeof(br));
	/* a washed stem at a time, as its tracks are made: its levels of its share alone. The mix
	 * has the stems that are not muted (par 6: a muted one's levels run on, so it is whole
	 * when it is back, as the device's track under a cut)
	 */
	for (int s = 0; s < ns; s++) {
		bool mute = p[6] >> s & 1u;

		for (int i = 0; i < nb; i++) { /* [0]: the stems' dry shares */
			il[i] = (float)W.in[s][2 * (o + i)];
			ir[i] = (float)W.in[s][2 * (o + i) + 1];
			bl[0][i] += only || mute ? 0.0f : il[i];
			br[0][i] += only || mute ? 0.0f : ir[i];
		}
		/* the cut curve: on what the grains get (not on the dry share) */
		cut_run(cut, s, 0, il, nb);
		cut_run(cut, s, 1, ir, nb);
		for (int i = 0; i < nb; i++) { /* (as the tracks hold sound: 16 bits) */
			W.mem[s][2 * ((W.mw + (uint32_t)i) & (WASH_MEMN - 1u))] = wash_i16(il[i]);
			W.mem[s][2 * ((W.mw + (uint32_t)i) & (WASH_MEMN - 1u)) + 1] = wash_i16(ir[i]);
		}
		for (int k = 0; k < n; k++) { /* every level runs: a bake is its track from the song's start */
			const uint8_t *rec = p + 8 + WASH_REC * k;
			/* the level's make-up on this stem: a byte, 0 none .. 255 WASH_MK_DB */
			float mk_db = (float)p[SP1LL_WASH_MK + WASH_LEVELS * s + k] * (WASH_MK_DB / 255.0f);
			float mk = fx_exp2(mk_db / 6.0206f);
			float ml[96], mr[96];

			if (rec[WASH_MEM]) {
				float c = (float)rec[WASH_MEM] * u, q = 1.0f + 3.0f * c * c, g = 0.75f;

				for (int it = 0; it < 6; it++) { /* 1 / sqrt(q), q in 1 .. 4 */
					g *= 1.5f - 0.5f * q * g * g;
				}

				for (int i = 0; i < nb; i++) {
					float sl = 0.0f, sr = 0.0f;

					for (int t = 0; t < 3; t++) {
						uint32_t at = (W.mw + (uint32_t)i - (uint32_t)(wash_tap[t] * (float)(48000 >> W.hs))) & (WASH_MEMN - 1u);

						sl += (float)W.mem[s][2 * at];
						sr += (float)W.mem[s][2 * at + 1];
					}
					ml[i] = g * (il[i] + c * sl);
					mr[i] = g * (ir[i] + c * sr);
				}
			}
			wash_lv_run(&W.lv[s][k], rec, rec[WASH_MEM] ? ml : il, rec[WASH_MEM] ? mr : ir, l, r, nb, mk);
			for (int i = 0; i < nb; i++) { /* as its track holds it */
				int16_t a = wash_i16(l[i]), b = wash_i16(r[i]);

				if (!s) {
					W.bake[k][2 * (o + i)] = a;
					W.bake[k][2 * (o + i) + 1] = b;
				}
				bl[k + 1][i] += mute ? 0.0f : (float)a;
				br[k + 1][i] += mute ? 0.0f : (float)b;
			}
		}
	}
	W.mw += (uint32_t)nb;
	for (int i = 0; i < nb; i++) {
		l[i] = ga * bl[lo][i] + gb * bl[hi][i];
		r[i] = ga * br[lo][i] + gb * br[hi][i];
	}
	if (ri[0]) { /* the ring: the band bank on the wash (not on the dry group) */
		float wg = lo ? 1.0f : gb, a = (float)ri[0] * u;

		if (p[2] != W.key) {
			W.key = p[2];
			fx_bank_key(&W.b, W.key & 15u, W.key >> 7, W.key >> 6 & 1u);
		}
		for (int i = 0; i < nb; i++) {
			W.b.in[i] = lo ? 0.5f * (l[i] + r[i]) : 0.5f * gb * (bl[1][i] + br[1][i]);
		}
		W.b.base = 0.0f;
		W.b.pitch = (float)ri[1] * u;
		W.b.decay = (float)ri[2] * u;
		W.b.tone = (float)ri[3] * u;
		W.b.wet = a * (float)ri[4] * u * (wg > 0.0f ? 1.0f : 0.0f);
		W.b.waves = (float)ri[5] * u;
		W.b.noise = (float)ri[6] * u;
		W.b.nrate = (float)ri[7] * u;
		W.b.ph += 0.002f * 0.05f * fx_exp2(7.64f * 0.5f);
		W.b.ph -= W.b.ph >= 1.0f ? 1.0f : 0.0f;
		fx_bank_set(&W.b, 1.0f);
		fx_bank_run(&W.b, l, r, nb);
	}
	for (int i = 0; i < nb && !only; i++) {
		l[i] += (float)W.rest[2 * (o + i)];
		r[i] += (float)W.rest[2 * (o + i) + 1];
	}
	if (co[0]) {
		float a = (float)co[0] * u;

		W.c.drive = a * (float)co[1] * u;
		W.c.wow = a * (float)co[2] * u;
		W.c.crush = a * (float)co[3] * u;
		W.c.tone = 1.0f + a * ((float)co[4] * u - 1.0f);
		W.c.noise = a * (float)co[5] * u;
		W.c.mix = 1.0f;
		fx_color_set(&W.c, 1.0f);
		fx_color_run(&W.c, l, r, nb);
	}
	if (sp[0]) {
		W.s.decay = (float)sp[1] * u;
		W.s.tone = (float)sp[2] * u;
		W.s.smear = (float)sp[3] * u;
		W.s.time = (float)sp[4] * u;
		W.s.mix = (float)sp[0] * u * (float)sp[5] * u;
		W.s.wet_only = false;
		fx_verb_set(&W.s, 1.0f);
		fx_verb_run(&W.s, l, r, nb);
	}
	for (int i = 0; i < nb; i++) {
		W.out[2 * (o + i)] = wash_master16(l[i]);
		W.out[2 * (o + i) + 1] = wash_master16(r[i]);
	}
}

int sp1ll_wash_master(int v)
{
	return wash_master16((float)v);
}

/* n frames (<= SP1LL_WASH_N), in engine blocks (96 >> hs frames; the last may be short). */
void sp1ll_wash_run(int n)
{
	int nb = ENG_BLOCK >> W.hs;

	fx_hs = W.hs;
	for (int o = 0; o < n; o += nb) {
		wash_block(o, n - o < nb ? n - o : nb);
	}
	fx_hs = 0;
}

/* ---- live: one song played as the device plays it, keys and faders as they come (the studio's
 * preview). The engine is the jam render's (R.E), the card the caller's (sp1ll_card_read).
 */
static struct {
	uint32_t skip; /* 48 kHz song frames the start was moved on by */
	uint64_t mean; /* the cycle model's sum since the last stat */
	uint32_t n, refused; /* refused: bit 5 x slot + node (4 = the split) since the last stat */
} LV;

static void p_trace(void *ctx, uint32_t block, const struct eng_ev *ev)
{
	(void)ctx;
	(void)block;
	if (ev->type == ENG_EV_REFUSE && ev->a < ENG_SLOTS && ev->v <= 4) {
		LV.refused |= 1u << (5 * ev->a + ev->v);
	}
}

/* The baked wash's layer as a set has it (a set record's first block: engine.h eng_wash_cfg), for
 * the song begun: after sp1ll_live_begin, before its first event.
 */
void sp1ll_live_wash(const uint8_t *set)
{
	eng_wash_cfg(&R.E.cfg, set);
}

/* The whole set as the device takes it (a set record's first block: its settings, the pad mode
 * with them, and its lanes, admitted; engine.h eng_lanes_set), and the CPU cap for this run:
 * pct 0 keeps the tuning record's (the device's, 85 % of the 1,333 cycles of a frame by
 * default); any other value replaces it for this run only, in percent of a frame, 255 at most
 * (255 = 3,399 cycles a frame: nothing a set can ask for is refused, so the model reads what
 * a combination costs where the device would refuse it). The lift is this renderer's alone:
 * the firmware never calls this and has no such setting. After sp1ll_live_begin (which sets
 * the tuning record's cap again), before its first event.
 */
void sp1ll_live_set(const uint8_t *set, uint32_t pct)
{
	if (pct) {
		R.E.cfg.budget_pct = (uint8_t)(pct < 255 ? pct : 255);
	}
	eng_lanes_set(&R.E, set);
}

int sp1ll_live_begin(uint32_t lba, uint32_t blocks, uint32_t skip, const uint8_t *tune, uint32_t tlen)
{
	struct eng_cfg c;
	struct sp1ll_tune t;
	struct eng_song s;

	sp1ll_tune_default(&t);
	if (tune && sp1ll_tune_load(&t, tune, tlen) > SP1LL_TUNE_CLAMPED) {
		sp1ll_tune_default(&t); /* a bad record: the device runs the defaults too */
	}
	eng_cfg_default(&c);
	sp1ll_tune_cfg(&t, &c);
	c.pair_blocks = 25;
	eng_init(&R.E, &c,
		 &(struct eng_port){.read = p_read, .playing = p_playing, .poweroff = p_off, .trace = p_trace});
	memset(&R.rq, 0, sizeof(R.rq));
	R.err = 0;
	R.blocks = 0;
	memset(&LV, 0, sizeof(LV));
	if (sp1ll_card_read(lba, 1, R.ev) || eng_song_parse(R.ev, lba, blocks, &s)) {
		return R.err = -1;
	}
	/* a start inside the song: every stem's extent on by whole blocks (ADPCM blocks stand
	 * alone), the frames, the downbeat and the cue with it
	 */
	uint32_t per = ENG_FPB << s.sh, k = skip / per;

	for (int i = 0; i < ENG_SLOTS; i++) {
		if (s.stem[i].blocks && k >= s.stem[i].blocks) {
			k = s.stem[i].blocks - 1;
		}
	}
	if (k) {
		LV.skip = k * per;
		for (int i = 0; i < ENG_SLOTS; i++) {
			if (s.stem[i].blocks) {
				s.stem[i].lba += k;
				s.stem[i].blocks -= k;
			}
		}
		s.frames = s.frames > LV.skip ? s.frames - LV.skip : 1;
		if (s.bpm) { /* the grid where it was: downbeat - skip, modulo a bar */
			double bar = (double)ENG_RATE * 60.0 * 65536.0 * (s.beats_per_bar ? s.beats_per_bar : 4) / s.bpm;
			double r = (double)LV.skip - (double)(uint64_t)((double)LV.skip / bar) * bar, d = s.downbeat - r;

			s.downbeat = (uint32_t)(d < 0.0 ? d + bar + 0.5 : d + 0.5);
		}
		s.cue = 0;
	}
	R.item = (struct eng_item){.lba = lba, .blocks = blocks, .kind = ENG_IT_SONG};
	if (s.nbake) { /* a song with a baked wash is played as a granular set plays it: Function's layer is the wash's */
		R.E.cfg.pads = ENG_PAD_GRAIN;
	}
	eng_load(&R.E, &s);
	eng_set_list(&R.E, &R.item, 1, 0);
	return 0;
}

/* A key (type 1, a = enum eng_key, v = 1 down) or a fader (type 2, a = 0-3, v = 0..1023). */
int sp1ll_live_ev(int type, int a, int v)
{
	return eng_post_input(&R.E, (struct eng_ev){.type = (uint8_t)type, .a = (uint8_t)a, .v = (uint16_t)v}) ? 0 : -1;
}

/* A new header (hdr, 512 B) for the song playing: the chains and macros that changed go in as
 * a scene's would (eng_chain_set: on-at-start nodes admitted in order, a 20 ms fade), playback
 * runs on. The stems' audio must be the same. The slots reloaded, or < 0.
 */
int sp1ll_live_hdr(const uint8_t *hdr)
{
	struct eng_song s;
	int n = 0;

	if (eng_song_parse(hdr, R.item.lba, R.item.blocks, &s)) {
		return -1;
	}
	for (int j = 0; j < ENG_SONGS; j++) {
		struct eng_tl *t = &R.E.tl[j];

		if (!t->used || t->song.lba != R.item.lba) {
			continue;
		}
		for (int i = 0; i < ENG_SLOTS; i++) {
			bool ch = memcmp(t->song.stem[i].chain, s.stem[i].chain, 48) != 0;

			if (!ch && !memcmp(t->song.stem[i].macro, s.stem[i].macro, 25)) {
				continue;
			}
			memcpy(t->song.stem[i].chain, s.stem[i].chain, 48);
			memcpy(t->song.stem[i].macro, s.stem[i].macro, 25);
			for (int k = 0; k < ENG_SLOTS; k++) {
				if (R.E.slot[k].mtl == j && R.E.slot[k].mstem == i) {
					eng_chain_set(&R.E, k, t->song.stem[i].chain);
					n++;
				}
			}
		}
	}
	return n;
}

int sp1ll_live_step(int16_t *out)
{
	if (R.err) {
		return R.err;
	}
	if (R.rq.busy) { /* reads are served at once */
		R.rq.busy = false;
		int ok = sp1ll_card_read(R.rq.lba, R.rq.n, R.rq.dst) == 0;

		(void)eng_post_io(&R.E, (struct eng_ev){.type = ENG_EV_READ, .v = (uint16_t)ok});
	}
	eng_render(&R.E, out);
	R.blocks++;
	LV.mean += (uint64_t)(eng_fx_cycles(&R.E) - eng_fx_budget(&R.E));
	LV.n++;
	return 0;
}

/* s[18]: song frame (48 kHz, from the song's start), cycle model per frame (the device's
 * report: the effects + what the voices and reads take), its cap, the model's mean since the
 * last call, nacks, refusals, playing, hs, the 8 LEDs (0..1023), blocks, the refused nodes since
 * the last call (bit 5 x slot + node, 4 = the split), the wash's levels, the last refusal (struct
 * eng_nk: why, wash << 4, line << 8), its cycles asked (why ENG_NK_CPU; against the cap, s[2]).
 */
void sp1ll_live_stats(uint32_t s[21])
{
	const struct eng *e = &R.E;
	int cap = ENG_CPU_FRAME * e->cfg.budget_pct / 100;
	uint32_t pos = 0;

	for (int j = 0; j < ENG_SONGS; j++) {
		if (e->tl[j].used && e->tl[j].song.lba == R.item.lba) {
			pos = (uint32_t)(e->tl[j].S > 0 ? e->tl[j].S : 0) + LV.skip;
			break;
		}
	}
	s[0] = pos;
	s[1] = (uint32_t)(eng_fx_cycles(e) + cap - eng_fx_budget(e));
	s[2] = (uint32_t)cap;
	s[3] = LV.n ? (uint32_t)((int64_t)LV.mean / LV.n + cap) : s[1];
	s[4] = e->nacks;
	s[5] = e->refusals;
	s[6] = e->playing;
	s[7] = (uint32_t)eng_hs(e);
	for (int i = 0; i < 8; i++) {
		s[8 + i] = e->led[i];
	}
	s[16] = R.blocks;
	s[17] = LV.refused;
	/* the baked wash: a nibble a slot, the level its voice reads (0: its stem; 15: none, or in
	 * a freeze's loop), and from bit 16 the same of the voice it crossfades to (15: none)
	 */
	s[18] = 0;
	for (int n = 0; n < ENG_SLOTS; n++) {
		const struct eng_slot *sl = &e->slot[n];
		uint32_t a = sl->va >= 0 && e->voice[sl->va].bk < 15 ? e->voice[sl->va].bk : 15u;
		uint32_t b = sl->vb >= 0 && !e->voice[sl->vb].hold && e->voice[sl->vb].bk < 15 ? e->voice[sl->vb].bk : 15u;

		s[18] |= a << (4 * n) | b << (16 + 4 * n);
	}
	s[19] = (uint32_t)e->nk.why | (uint32_t)e->nk.wash << 4 | (uint32_t)e->nk.line << 8;
	s[20] = e->nk.ask;
	LV.mean = 0;
	LV.n = 0;
	LV.refused = 0;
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

/* live: a 512 B buffer for the tune record and headers going in; one block out (wout) */
static uint8_t wbuf[512];
static uint32_t wlive[21];

uint8_t *sp1ll_live_buf(void)
{
	return wbuf;
}

int sp1ll_live_next(void)
{
	return sp1ll_live_step(wout);
}

uint32_t *sp1ll_live_stat(void)
{
	sp1ll_live_stats(wlive);
	return wlive;
}
#endif
