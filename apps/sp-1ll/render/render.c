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
	double lc[SP1LL_WASH_STEMS][2][4]; /* the cut's high-pass: a channel's two stages, each its last input and output */
	double cz[SP1LL_WASH_STEMS][2][SP1LL_WASH_CUT_SECS][2]; /* the cut's sections: a channel's, two numbers each */
	double cut[SP1LL_WASH_CUT_F]; /* the cut's filter (sp1ll_wash_cut), for cutb at hs */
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
#define CUT_PER    4    /* shelves an octave */
#define CUT_FIRST  16.0 /* the lowest shelf, Hz */
#define CUT_SHELVES 42  /* (16 Hz .. 20 kHz) */
#define CUT_PEAKS  3    /* peaks a point, a sixth of an octave apart */
#define CUT_GRID   184  /* the frequencies the fit looks at: 16 an octave, 8 Hz .. 20 kHz */
#define CUT_ITER   12
#define CUT_UNDER  14.0 /* the high-pass that is always there, Hz (24 dB an octave: a quarter of a dB down at 20 Hz, 12 at 10, 36 at 5) */
#define CUT_AFTER  3    /* steps more, once the sections with under CUT_LEAST dB to do are out */
#define CUT_LEAST  0.1
#define CUT_NEAR   (1.0 / 16.0) /* the grid's places this near a point (octaves) weigh CUT_AT in the fit: the point is what was drawn */
#define CUT_AT     4.0
#define CUT_LN2    0.69314718055994531
#define CUT_LN10   2.30258509299404568
#define CUT_PI     3.14159265358979324

/* (no libm here: e ^ x, ln x, cos and sin, to a double's last digits over the ranges the design asks) */
static double cut_exp(double x)
{
	double y = x * (1.0 / 256.0), t = 1.0, sum = 1.0;

	for (int i = 1; i < 12; i++) {
		t *= y / (double)i;
		sum += t;
	}
	for (int i = 0; i < 8; i++) {
		sum *= sum;
	}
	return sum;
}

static double cut_ln(double x)
{
	double e = 0.0;

	if (!(x > 1e-300)) {
		return -690.0;
	}
	while (x > 1.5) {
		x *= 0.5;
		e += 1.0;
	}
	while (x < 0.75) {
		x *= 2.0;
		e -= 1.0;
	}
	double t = (x - 1.0) / (x + 1.0), t2 = t * t, p = t, sum = 0.0;

	for (int i = 1; i < 24; i += 2) {
		sum += p / (double)i;
		p *= t2;
	}
	return 2.0 * sum + e * CUT_LN2;
}

static double cut_sqrt(double x)
{
	return x > 0.0 ? cut_exp(0.5 * cut_ln(x)) : 0.0;
}

static void cut_cs(double x, double *c, double *s)
{
	double y = x * 0.125, y2 = y * y, tc = 1.0, ts = y, co = 1.0, si = y;

	for (int i = 1; i < 8; i++) {
		tc *= -y2 / (double)((2 * i - 1) * (2 * i));
		ts *= -y2 / (double)((2 * i) * (2 * i + 1));
		co += tc;
		si += ts;
	}
	for (int i = 0; i < 3; i++) {
		double c2 = co * co - si * si;

		si = 2.0 * si * co;
		co = c2;
	}
	*c = co;
	*s = si;
}

static double cut_hz(const uint8_t *q, int i)
{
	return 20.0 * cut_exp(3.0 * CUT_LN10 * (double)(q[2 + 3 * i] | q[3 + 3 * i] << 8) * (1.0 / 65535.0));
}

static double cut_db(const uint8_t *q, int i)
{
	return -48.0 * (double)q[4 + 3 * i] * (1.0 / 255.0);
}

/* The line the filter is fitted to: the points (x: octaves, log2 Hz; d: dB) and the join. */
typedef struct {
	int n, join;
	double x[SP1LL_WASH_CUT_PTS], d[SP1LL_WASH_CUT_PTS];
} cut_line;

static double cut_target(const cut_line *l, double x)
{
	int i = 0;

	if (x <= l->x[0]) {
		return l->d[0];
	}
	if (x >= l->x[l->n - 1]) {
		return l->d[l->n - 1];
	}
	while (l->x[i + 1] <= x) {
		i++;
	}
	double w = l->x[i + 1] - l->x[i], d = l->d[i + 1] - l->d[i], t = w > 1e-9 ? (x - l->x[i]) / w : 1.0;

	if (l->join == 2) { /* curved: flat at the two points */
		t = t * t * (3.0 - 2.0 * t);
	} else if (l->join == 0) { /* stepped: flat from the points, the whole step half way, over half an octave or 24 dB an octave */
		double ad = d < 0.0 ? -d : d, ramp = ad * (1.0 / 24.0) > 0.5 ? ad * (1.0 / 24.0) : 0.5;

		ramp = ramp < w ? ramp / w : 1.0;
		t = (t - 0.5) / ramp + 0.5;
		t = t < 0.0 ? 0.0 : t > 1.0 ? 1.0 : t;
		t = t * t * (3.0 - 2.0 * t);
	}
	return l->d[i] + d * t;
}

/* A section of the cascade (b0 b1 b2 a1 a2) at w = 2 pi f / fs, g dB. The shelf: g below w, 0
 * above (the cookbook's low shelf at slope 2.5, steeper than one without a bump: the fit's
 * neighbors take the bumps off). The peak: g at w, a quarter octave wide where it is at 0.4 g.
 */
static void cut_shelf(double *c, double w, double g)
{
	double A = cut_exp(g * (CUT_LN10 / 40.0)), co, si, in = (A + 1.0 / A) * (1.0 / 2.5 - 1.0) + 2.0;

	cut_cs(w, &co, &si);
	double q = cut_sqrt(A) * si * cut_sqrt(in > 0.01 ? in : 0.01), n = 1.0 / ((A + 1.0) + (A - 1.0) * co + q);

	c[0] = A * ((A + 1.0) - (A - 1.0) * co + q) * n;
	c[1] = 2.0 * A * ((A - 1.0) - (A + 1.0) * co) * n;
	c[2] = A * ((A + 1.0) - (A - 1.0) * co - q) * n;
	c[3] = -2.0 * ((A - 1.0) + (A + 1.0) * co) * n;
	c[4] = ((A + 1.0) + (A - 1.0) * co - q) * n;
}

static void cut_peak(double *c, double w, double g)
{
	double G = cut_exp(g * (CUT_LN10 / 20.0)), GB = cut_exp(0.4 * g * (CUT_LN10 / 20.0)), co, si, hc, hs;
	double B = w * 0.17350449, be = 1.0, up = GB * GB - 1.0, dn = G * G - GB * GB;

	B = B < 0.9 * CUT_PI ? B : 0.9 * CUT_PI;
	cut_cs(w, &co, &si);
	cut_cs(0.5 * B, &hc, &hs);
	if (g > 1e-6 || g < -1e-6) {
		be = cut_sqrt((up < 0.0 ? -up : up) / (dn < 0.0 ? -dn : dn));
	}
	be *= hs / hc;
	double n = 1.0 / (1.0 + be);

	c[0] = (1.0 + G * be) * n;
	c[1] = -2.0 * co * n;
	c[2] = (1.0 - G * be) * n;
	c[3] = c[1];
	c[4] = (1.0 - be) * n;
}

/* The high-pass under everything, whatever the curve: nothing under 20 Hz reaches the grains.
 * Two sections (c[0 .. 9]) at w, a fourth-order Butterworth's (Q 0.5412 and 1.3066). It is not
 * part of what the curve is fitted to (the fit would lift what it takes back up).
 */
static void cut_under(double *c, double w)
{
	static const double q[2] = { 0.54119610, 1.30656296 };
	double co, si;

	cut_cs(w, &co, &si);
	for (int j = 0; j < 2; j++, c += 5) {
		double al = si / (2.0 * q[j]), n = 1.0 / (1.0 + al);

		c[0] = 0.5 * (1.0 + co) * n;
		c[1] = -(1.0 + co) * n;
		c[2] = c[0];
		c[3] = -2.0 * co * n;
		c[4] = (1.0 - al) * n;
	}
}

/* The fit's table: the sections' places (w; the shelves first), the grid's cos w, sin w, cos 2w,
 * sin 2w and target, and the least squares' own room.
 */
static struct {
	int secs, shelves, grid;
	uint8_t off[SP1LL_WASH_CUT_SECS]; /* a section the fit found next to nothing for: left out, the others fitted again without it */
	double w[SP1LL_WASH_CUT_SECS], g[SP1LL_WASH_CUT_SECS], best[SP1LL_WASH_CUT_SECS], all[SP1LL_WASH_CUT_SECS];
	double trig[CUT_GRID][4], want[CUT_GRID], fixed[CUT_GRID], is[CUT_GRID], err[CUT_GRID], wt[CUT_GRID], at[CUT_GRID];
	double jac[SP1LL_WASH_CUT_SECS][CUT_GRID], eq[SP1LL_WASH_CUT_SECS][SP1LL_WASH_CUT_SECS + 1];
} CF;

static void cut_section(double *c, int k, double g)
{
	if (k < CF.shelves) {
		cut_shelf(c, CF.w[k], g);
	} else {
		cut_peak(c, CF.w[k], g);
	}
}

/* 10 log10 |H|^2 of a section at grid frequency i */
static double cut_sec_db(const double *c, int i)
{
	const double *t = CF.trig[i];
	double nr = c[0] + c[1] * t[0] + c[2] * t[2], ni = c[1] * t[1] + c[2] * t[3];
	double dr = 1.0 + c[3] * t[0] + c[4] * t[2], di = c[3] * t[1] + c[4] * t[3];

	return (10.0 / CUT_LN10) * cut_ln((nr * nr + ni * ni) / (dr * dr + di * di));
}

/* The cascade's response at gains g over the grid (CF.is), and what the fit pays for it: the
 * squares of what is off the target, CUT_AT x next to a point, 30 x for anything over the highest point, and under a
 * target on the floor next to nothing (deeper is as good).
 */
static double cut_cost(const double *g, double top)
{
	double c[5], cost = 0.0;

	for (int i = 0; i < CF.grid; i++) {
		CF.is[i] = CF.fixed[i];
	}
	for (int k = 0; k < CF.secs; k++) {
		if (g[k] == 0.0) {
			continue;
		}
		cut_section(c, k, g[k]);
		for (int i = 0; i < CF.grid; i++) {
			CF.is[i] += cut_sec_db(c, i);
		}
	}
	for (int i = 0; i < CF.grid; i++) {
		double e = CF.want[i] - CF.is[i];

		CF.err[i] = e;
		CF.wt[i] = CF.want[i] < -47.5 ? (e < 0.0 ? 1.0 : 0.05) : CF.is[i] > top ? 30.0 : CF.at[i];
		cost += CF.wt[i] * e * e;
	}
	return cost;
}

/* One step of the least squares: the response's slope by each gain (a dB up less a dB down,
 * half each), the normal equations (a little weight on the step itself), solved in place.
 */
static void cut_step(double *g)
{
	const int n = CF.secs;
	double up[5], dn[5];

	for (int k = 0; k < n; k++) {
		cut_section(up, k, g[k] + 0.5);
		cut_section(dn, k, g[k] - 0.5);
		for (int i = 0; i < CF.grid; i++) {
			CF.jac[k][i] = CF.off[k] ? 0.0 : cut_sec_db(up, i) - cut_sec_db(dn, i);
		}
	}
	for (int a = 0; a < n; a++) {
		for (int b = 0; b <= n; b++) {
			const double *other = b < n ? CF.jac[b] : CF.err;
			double sum = 0.0;

			for (int i = 0; i < CF.grid; i++) {
				sum += CF.wt[i] * CF.jac[a][i] * other[i];
			}
			CF.eq[a][b] = sum;
		}
		CF.eq[a][a] += 0.3;
	}
	for (int col = 0; col < n; col++) {
		int p = col;

		for (int r = col + 1; r < n; r++) {
			double x = CF.eq[r][col], y = CF.eq[p][col];

			if ((x < 0.0 ? -x : x) > (y < 0.0 ? -y : y)) {
				p = r;
			}
		}
		for (int b = col; b <= n && p != col; b++) {
			double t = CF.eq[col][b];

			CF.eq[col][b] = CF.eq[p][b];
			CF.eq[p][b] = t;
		}
		for (int r = 0; r < n; r++) {
			double m = r == col ? 0.0 : CF.eq[r][col] / CF.eq[col][col];

			for (int b = col; b <= n && m != 0.0; b++) {
				CF.eq[r][b] -= m * CF.eq[col][b];
			}
		}
	}
	for (int k = 0; k < n; k++) {
		double v = g[k] + CF.eq[k][n] / CF.eq[k][k];

		g[k] = v > 60.0 ? 60.0 : v < -60.0 ? -60.0 : v;
	}
}

/* The least squares from CF.g, n steps: the best gains met in CF.best, and their cost. */
static double cut_fit(int n, double top)
{
	double cost = cut_cost(CF.g, top);

	memcpy(CF.best, CF.g, sizeof(CF.g));
	for (int it = 0; it < n; it++) {
		cut_step(CF.g);
		double now = cut_cost(CF.g, top);

		if (now < cost) {
			cost = now;
			memcpy(CF.best, CF.g, sizeof(CF.g));
		}
	}
	return cost;
}

static void cut_design(const uint8_t *q, double fs, double *v)
{
	cut_line l = { .n = q[0] > SP1LL_WASH_CUT_PTS ? SP1LL_WASH_CUT_PTS : q[0], .join = q[1] };
	const double top = 0.45 * fs < 20000.0 ? 0.45 * fs : 20000.0, most = 0.47 * fs;
	double highest = -48.0, base, cost, was;

	memset(v, 0, sizeof(double) * SP1LL_WASH_CUT_F);
	v[0] = 1.0;
	if (l.n < 2) { /* no curve: nothing but the high-pass under 20 Hz */
		cut_under(v + 4, 2.0 * CUT_PI * CUT_UNDER / fs);
		v[3] = 2.0;
		return;
	}
	for (int i = 0; i < l.n; i++) {
		l.x[i] = cut_ln(cut_hz(q, i)) * (1.0 / CUT_LN2);
		l.d[i] = cut_db(q, i);
		highest = l.d[i] > highest ? l.d[i] : highest;
	}
	base = cut_target(&l, cut_ln(top) * (1.0 / CUT_LN2)); /* (the line at the top of what the rate holds: the cascade is 0 dB up there) */
	v[0] = cut_exp(base * (CUT_LN10 / 20.0));
	if (q[4] == 255) { /* the first point on the floor: the high-pass, an octave under it */
		double co, si;

		cut_cs(CUT_PI * 0.5 * cut_hz(q, 0) / fs, &co, &si);
		v[1] = 1.0 / (1.0 + si / co);
		v[2] = (1.0 - si / co) * v[1];
	}
	cut_under(v + 4, 2.0 * CUT_PI * CUT_UNDER / fs);
	/* the sections: a shelf every quarter octave, and three peaks around each point */
	CF.shelves = 0;
	for (double f = CUT_FIRST; f <= top && CF.shelves < CUT_SHELVES; f *= 1.189207115002721) {
		CF.w[CF.shelves++] = 2.0 * CUT_PI * f / fs;
	}
	CF.secs = CF.shelves;
	for (int i = 0; i < l.n; i++) {
		for (int j = 0; j < CUT_PEAKS; j++) {
			double f = cut_exp((l.x[i] + (double)(j - 1) * (1.0 / 6.0)) * CUT_LN2);

			CF.w[CF.secs++] = 2.0 * CUT_PI * (f < most ? f : most) / fs;
		}
	}
	/* the grid: its target, and what the high-pass does there already */
	CF.grid = 0;
	for (double x = 3.0; x <= cut_ln(top) * (1.0 / CUT_LN2) && CF.grid < CUT_GRID; x += 1.0 / 16.0) {
		double w = 2.0 * CUT_PI * cut_exp(x * CUT_LN2) / fs, *t = CF.trig[CF.grid];

		cut_cs(w, &t[0], &t[1]);
		cut_cs(2.0 * w, &t[2], &t[3]);
		CF.want[CF.grid] = cut_target(&l, x);
		CF.fixed[CF.grid] = base;
		CF.at[CF.grid] = 1.0;
		for (int i = 0; i < l.n; i++) {
			double d = x - l.x[i];

			if (d < CUT_NEAR && d > -CUT_NEAR) {
				CF.at[CF.grid] = CUT_AT;
			}
		}
		if (v[1] > 0.0) {
			CF.fixed[CF.grid] += (20.0 / CUT_LN10) * cut_ln(v[1] * v[1] * (2.0 - 2.0 * t[0]) / (1.0 - 2.0 * v[2] * t[0] + v[2] * v[2]));
		}
		CF.grid++;
	}
	/* a start: each shelf the step the line takes across it; then the least squares, the best kept */
	was = base;
	for (int k = CF.secs - 1; k >= 0; k--) {
		CF.g[k] = 0.0;
		if (k < CF.shelves) {
			double at = cut_target(&l, cut_ln(CF.w[k] * fs / (2.0 * CUT_PI)) * (1.0 / CUT_LN2) - 0.5 / CUT_PER);

			CF.g[k] = at - was;
			was = at;
		}
	}
	memset(CF.off, 0, sizeof(CF.off));
	cost = cut_fit(CUT_ITER, highest);
	/* the sections with next to nothing to do taken out and the rest fitted to that: a shorter
	 * run, kept if the line is as good without them (a tenth of a dB, as a mean)
	 */
	memcpy(CF.all, CF.best, sizeof(CF.g));
	memcpy(CF.g, CF.best, sizeof(CF.g));
	for (int k = 0; k < CF.secs; k++) {
		if (CF.g[k] < CUT_LEAST && CF.g[k] > -CUT_LEAST) {
			CF.off[k] = 1;
			CF.g[k] = 0.0;
		}
	}
	if (cut_fit(CUT_AFTER, highest) > cost + 0.01 * (double)CF.grid) {
		memcpy(CF.best, CF.all, sizeof(CF.g));
	}
	v[3] = (double)(2 + CF.secs);
	for (int k = 0; k < CF.secs; k++) {
		double *c = v + 4 + 5 * (2 + k), g = CF.best[k];

		c[0] = 1.0; /* (a section with nothing to do: left out of the run) */
		if (g != 0.0) {
			cut_section(c, k, g);
		}
	}
}

const double *sp1ll_wash_cut(int hs)
{
	uint8_t h = (uint8_t)(hs ? 1 : 0);

	if (h != W.cuths || memcmp(W.cutb, W.par + SP1LL_WASH_CUT, sizeof(W.cutb))) {
		W.cuths = h;
		memcpy(W.cutb, W.par + SP1LL_WASH_CUT, sizeof(W.cutb));
		cut_design(W.cutb, (double)(48000 >> h), W.cut);
	}
	return W.cut;
}

/* Stem s through the cut, in place (l, r: its two channels). The block is taken as doubles
 * once, goes through the high-pass and every section, and back (not to a float and back at
 * each of 62 sections); a section runs both channels in one loop: a channel's next sample
 * waits for its last, the other channel's does not, so the two overlap in the processor
 * (a 48 kHz stem-minute of a fresh wash's cut: 3.2 s one float at a time, 0.9 s so).
 */
static void cut_run(const double *v, int s, float *l, float *r, int nb)
{
	double (*z)[4] = W.lc[s], a = v[1], b = v[2], d[2][SP1LL_WASH_N];
	int secs = (int)v[3];

	for (int i = 0; i < nb; i++) {
		d[0][i] = (double)l[i];
		d[1][i] = (double)r[i];
	}
	for (int c = 0; c < 2 && a > 0.0; c++) { /* (a first point on the floor: its two one-pole high-passes) */
		for (int i = 0; i < nb; i++) {
			double y = a * (d[c][i] - z[c][0]) + b * z[c][1], o = a * (y - z[c][2]) + b * z[c][3];

			z[c][0] = d[c][i];
			z[c][1] = y;
			z[c][2] = y;
			z[c][3] = o;
			d[c][i] = o;
		}
	}
	for (int j = 0; j < secs; j++) {
		const double *k = v + 4 + 5 * j;
		const double b0 = k[0], b1 = k[1], b2 = k[2], a1 = k[3], a2 = k[4];
		double *tl = W.cz[s][0][j], *tr = W.cz[s][1][j], l0 = tl[0], l1 = tl[1], r0 = tr[0], r1 = tr[1];

		if (b1 == 0.0 && b2 == 0.0) { /* (a section with nothing to do) */
			tl[0] = tl[1] = tr[0] = tr[1] = 0.0;
			continue;
		}
		for (int i = 0; i < nb; i++) {
			double xl = d[0][i], xr = d[1][i], yl = b0 * xl + l0, yr = b0 * xr + r0;

			l0 = b1 * xl - a1 * yl + l1;
			r0 = b1 * xr - a1 * yr + r1;
			l1 = b2 * xl - a2 * yl;
			r1 = b2 * xr - a2 * yr;
			d[0][i] = yl;
			d[1][i] = yr;
		}
		/* (a tail run down to nothing is nothing: numbers that small cost the processor) */
		tl[0] = l0 < 1e-30 && l0 > -1e-30 ? 0.0 : l0;
		tl[1] = l1 < 1e-30 && l1 > -1e-30 ? 0.0 : l1;
		tr[0] = r0 < 1e-30 && r0 > -1e-30 ? 0.0 : r0;
		tr[1] = r1 < 1e-30 && r1 > -1e-30 ? 0.0 : r1;
	}
	for (int i = 0; i < nb; i++) {
		l[i] = (float)(d[0][i] * v[0]);
		r[i] = (float)(d[1][i] * v[0]);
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
	const double *cut = sp1ll_wash_cut(W.hs);
	float x[2][SP1LL_WASH_N];

	n = n < 0 ? 0 : n > SP1LL_WASH_N ? SP1LL_WASH_N : n;
	for (int i = 0; i < 2 * n; i++) {
		x[i & 1][i >> 1] = (float)W.in[0][i];
	}
	cut_run(cut, 0, x[0], x[1], n);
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
	const double *cut = sp1ll_wash_cut(W.hs);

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
		cut_run(cut, s, il, ir, nb);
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
	uint32_t k;    /* the same in stem blocks, where the song has baked speeds (else 0) */
	struct eng_song whole, cut; /* the song on the card, and as the engine has it: from the start moved on */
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

/* A start inside a song with baked speeds. The engine lays a speed's tracks out by the song it
 * was given (the frames left from the start), the card has them by the whole song: a read in
 * one of them is the same track on the card, as far on as the start was moved at that speed.
 */
static uint32_t live_lba(uint32_t lba)
{
	static const uint8_t num[6] = {2, 3, 4, 3, 2, 1}, den[6] = {1, 2, 3, 4, 3, 2}; /* a step's blocks for one at x 1 */
	int nw = LV.cut.nbake ? __builtin_popcount(LV.cut.bgrp) : 0;

	for (int j = 0; LV.k && j < 6; j++) {
		for (int i = 0; i < ENG_SLOTS + nw * LV.cut.nbake; i++) {
			int n = i < ENG_SLOTS ? i : (i - ENG_SLOTS) / LV.cut.nbake, lv = i < ENG_SLOTS ? 0 : 1 + (i - ENG_SLOTS) % LV.cut.nbake;
			uint32_t nb, all, at = eng_spd_track(&LV.cut, n, lv, eng_spd_step[j], &nb);

			if (nb && lba >= at && lba < at + nb) {
				return eng_spd_track(&LV.whole, n, lv, eng_spd_step[j], &all) + (lba - at) + LV.k * num[j] / den[j];
			}
		}
	}
	return lba;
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
	k -= s.spd ? k % 12 : 0; /* (baked speeds: whole blocks at every step, 1/2 to 4/3 of these) */
	if (k) {
		LV.skip = k * per;
		LV.k = s.spd ? k : 0;
		LV.whole = s;
		for (int i = 0; i < ENG_SLOTS; i++) {
			if (s.stem[i].blocks) {
				s.stem[i].lba += k;
				s.stem[i].blocks -= k;
			}
		}
		s.bake += k; /* (each bake's track starts as far on: the tracks are one length) */
		s.frames = s.frames > LV.skip ? s.frames - LV.skip : 1;
		if (s.bpm) { /* the grid where it was: downbeat - skip, modulo a bar */
			double bar = (double)ENG_RATE * 60.0 * 65536.0 * (s.beats_per_bar ? s.beats_per_bar : 4) / s.bpm;
			double r = (double)LV.skip - (double)(uint64_t)((double)LV.skip / bar) * bar, d = s.downbeat - r;

			s.downbeat = (uint32_t)(d < 0.0 ? d + bar + 0.5 : d + 0.5);
		}
		s.cue = 0;
		LV.cut = s;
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
		int ok = sp1ll_card_read(live_lba(R.rq.lba), R.rq.n, R.rq.dst) == 0;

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
void sp1ll_live_stats(uint32_t s[24])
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
	/* what a song loaded again in the song's place takes with it: the song speed's step (+ 3:
	 * 0 .. 6, 3 = x 1) and the slots cut (bit n)
	 */
	s[21] = (uint32_t)(e->spd_i + 3);
	s[22] = 0;
	for (int n = 0; n < ENG_SLOTS; n++) {
		s[22] |= e->slot[n].cut ? 1u << n : 0u;
	}
	s[23] = e->spd_forced; /* song speed steps landed with a stem not read ahead (expected 0) */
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
static uint32_t wlive[24];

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
