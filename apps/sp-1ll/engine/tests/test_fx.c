/*
 * Host test for the sp-1ll effect DSP (fx.c), each block alone: the filter modes' responses
 * (lp / hp corners, scoop depth and its notch, the mids band's level and width), the echo-verb's
 * decay time and tail, the duck's envelope timing and pump, the tape stop curve's math, then
 * every effect at extreme settings (finite, bounded, no denormals) and its host cycles per
 * frame; the split: LR2 / LR4 lows + highs flat, with a color on the highs and the clean path
 * aligned, and the blend without a crossover free of a comb once aligned.
 * Run: apps/sp-1ll/engine/tests/run.sh
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "fx.h"

#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#define TICKS() __rdtsc()
#define TICK_UNIT "host cycles"
#else
#define TICKS() ((unsigned long long)clock() * 1000000ull / CLOCKS_PER_SEC)
#define TICK_UNIT "host us"
#endif

static int fails, checks;
#define CHECK(c)                                                                          \
	do {                                                                              \
		checks++;                                                                 \
		if (!(c)) {                                                               \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);               \
			fails++;                                                          \
		}                                                                         \
	} while (0)

#define N 96

static struct fx_bank BK;
#define PI2 6.283185307179586

static double db(double x)
{
	return 20.0 * log10(x > 1e-12 ? x : 1e-12);
}

static struct fx_filter F;

/* A filter set up in mode m: center knob f1, f2, scoop width, the DJ value. */
static void filt(int m, float f1, float f2, float sw, float dj)
{
	fx_filter_init(&F);
	F.mode = (uint8_t)m;
	F.f1 = f1;
	F.f2 = f2;
	F.sw = sw;
	F.mix = 1.0f;
	F.dj = dj;
}

/* Steady-state gain (dB) of the filter at hz: a sine through it, the last half's RMS. */
static double gain(double hz)
{
	static float l[N], r[N];
	double in = 0.0, out = 0.0;
	struct fx_filter f = F;
	int blocks = 1000;

	for (int b = 0; b < blocks; b++) {
		for (int i = 0; i < N; i++) {
			l[i] = r[i] = (float)(10000.0 * sin(PI2 * hz * (b * N + i) / 48000.0));
		}
		double e = 0.0;

		for (int i = 0; i < N; i++) {
			e += (double)l[i] * l[i];
		}
		fx_filter_set(&f, 0.0f, 1.0f);
		fx_filter_run(&f, l, r, N);
		if (b >= blocks / 2) {
			in += e;
			for (int i = 0; i < N; i++) {
				out += (double)l[i] * l[i];
			}
		}
	}
	return 10.0 * log10(out / in);
}

/* The band's -3 dB edges below / above the center c (relative to the peak), octaves. */
static double width(double c, double peak)
{
	double lo = c, hi = c;

	while (gain(lo) > peak - 3.0 && lo > 20.0) {
		lo /= 1.01;
	}
	while (gain(hi) > peak - 3.0 && hi < 20000.0) {
		hi *= 1.01;
	}
	return log2(hi / lo);
}

static void test_lphp(void)
{
	/* lp at DJ -0.5: 20 kHz x 2^(-8.966 / 2) = 896 Hz, Q 0.707 (-3 dB at the corner) */
	filt(FX_LPHP, 0.5f, 0.0f, 0.0f, -0.5f);
	double fc = 20000.0 * pow(2.0, -8.9657843 * 0.5);

	CHECK(fabs(gain(fc) + 3.0) < 0.5);
	CHECK(fabs(gain(fc / 8.0)) < 0.2);
	CHECK(gain(fc * 8.0) < -30.0);
	/* hp at DJ +0.5: 20 Hz x 2^(8.966 / 2) = 446 Hz */
	filt(FX_LPHP, 0.5f, 0.0f, 0.0f, 0.5f);
	fc = 20.0 * pow(2.0, 8.9657843 * 0.5);
	CHECK(fabs(gain(fc) + 3.0) < 0.5);
	CHECK(fabs(gain(fc * 8.0)) < 0.2);
	CHECK(gain(fc / 8.0) < -30.0);
	/* resonance 0.5: Q 2.83, +9 dB at the corner */
	filt(FX_LPHP, 0.5f, 0.5f, 0.0f, -0.5f);
	fc = 20000.0 * pow(2.0, -8.9657843 * 0.5);
	CHECK(fabs(gain(fc) - db(0.70710678 * 4.0)) < 0.5);
	/* the center: quiet (skipped, exactly dry) */
	filt(FX_LPHP, 128.0f / 255.0f, 0.3f, 0.0f, 0.0f);
	fx_filter_set(&F, 0.0f, 1.0f);
	fx_filter_set(&F, 0.0f, 1.0f);
	CHECK(fx_filter_quiet(&F));
	printf("  filter lp / hp: corners -3 dB +-0.5, resonance, center quiet\n");
}

static void test_scoop(void)
{
	/* depth knob 0.51: -15 dB, at DJ +0.1 the band sits at 200 Hz */
	filt(FX_SCOOP, 0.5f, 0.51f, 0.5f, 0.1f);
	double g = gain(200.0);

	printf("  scoop: depth -15 dB knob -> %.2f dB at the center", g);
	CHECK(fabs(g + 15.0) <= 1.0);
	CHECK(fabs(gain(20.0)) < 0.5 && fabs(gain(8000.0)) < 0.5);
	/* the depth knob's bottom zone: a notch */
	filt(FX_SCOOP, 0.5f, 0.0f, 0.5f, 0.1f);
	g = gain(200.0);
	printf(", notch %.1f dB", g);
	CHECK(g <= -40.0);
	/* DJ down: the cut deepens to a notch at the bottom, at the node's own center */
	double c0 = 100.0 * pow(2.0, 6.3219281 * 0.5);

	filt(FX_SCOOP, 0.5f, 0.51f, 0.5f, -0.5f);
	g = gain(c0);
	printf(", DJ -0.5 %.2f dB (-12.04)", g);
	CHECK(fabs(g - db(0.25)) <= 1.0);
	filt(FX_SCOOP, 0.5f, 0.51f, 0.5f, -1.0f);
	g = gain(c0);
	printf(", DJ -1 %.1f dB\n", g);
	CHECK(g <= -40.0);
}

static void test_mids(void)
{
	/* width knob 0.5: 3 x 0.1^0.5 = 0.949 octaves; DJ +0.1: the band at 200 Hz, full */
	filt(FX_MIDS, 0.5f, 0.5f, 0.0f, 0.1f);
	double g = gain(200.0), w = width(200.0, g), want = 3.0 * pow(0.1, 0.5);

	printf("  mids: %.2f dB at the center, width %.3f oct (%.3f)\n", g, w, want);
	CHECK(fabs(g) <= 0.5);
	CHECK(fabs(w - want) <= 0.2 * want);
	filt(FX_MIDS, 0.5f, 0.0f, 0.0f, 0.1f); /* 3 octaves */
	g = gain(200.0);
	w = width(200.0, g);
	CHECK(fabs(g) <= 0.5 && fabs(w - 3.0) <= 0.6);
}

/* Clicks: a 200 Hz + 1 kHz input through the filter while a change happens at block 50
 * (spread over its own ramp); the largest second difference there (a step in the signal is a
 * spike in it, a level or tone change is not) against the steady states'.
 */
static float click_eng;

static void click_change(int c, int b)
{
	switch (c) {
	case 0: /* latch: the 20 ms engage fade */
		click_eng = b < 50 ? 0.0f : b < 60 ? 0.1f * (float)(b - 49) : 1.0f;
		break;
	case 1: /* unlatch */
		click_eng = b < 50 ? 1.0f : b < 60 ? 1.0f - 0.1f * (float)(b - 49) : 0.0f;
		break;
	case 2: /* the DJ value through its center */
		F.dj = b < 50 ? -0.15f : b < 80 ? -0.15f + 0.01f * (float)(b - 49) : 0.15f;
		break;
	case 3: /* mode lp/hp -> scoop */
		F.mode = b < 50 ? FX_LPHP : FX_SCOOP;
		break;
	default: /* mode scoop -> mids */
		F.mode = b < 50 ? FX_SCOOP : FX_MIDS;
		break;
	}
}

static void test_clicks(void)
{
	static const char *name[] = {"latch", "unlatch", "center crossing", "lp -> scoop",
				     "scoop -> mids"};
	static float l[N], r[N];

	for (int c = 0; c < 5; c++) {
		double steady = 0.0, change = 0.0;
		float p1 = 0.0f, p2 = 0.0f;

		filt(c == 4 ? FX_SCOOP : FX_LPHP, 0.5f, 0.3f, 0.5f, -0.4f);
		click_eng = 1.0f;
		for (int b = 0; b < 200; b++) {
			for (int i = 0; i < N; i++) {
				double t = (b * N + i) / 48000.0;

				l[i] = r[i] = (float)(9000.0 * sin(PI2 * 200.0 * t) + 3000.0 * sin(PI2 * 1000.0 * t));
			}
			click_change(c, b);
			fx_filter_set(&F, 0.0f, click_eng);
			if (!fx_filter_quiet(&F)) {
				fx_filter_run(&F, l, r, N);
			}
			for (int i = 0; i < N; i++) {
				double d = fabs((double)l[i] - 2.0 * p1 + p2);

				p2 = p1;
				p1 = l[i];
				if (b >= 20 && (b < 49 || b >= 100)) {
					steady = d > steady ? d : steady;
				} else if (b >= 49 && b < 100) {
					change = d > change ? d : change;
				}
			}
		}
		printf("  click %-15s: 2nd difference %.1f in the change, %.1f steady\n", name[c], change,
		       steady);
		CHECK(change <= 1.25 * steady + 1.0);
	}
}

/* Echo-verb: a noise burst (ms long, amp of full scale), the wet in 10 ms windows, at both engine rates. Smear 0: the
 * repeats stand alone (the first at the time knob's delay, each down by about the feedback,
 * next to nothing between them); smear at its top: the same energy spread between the repeats
 * (a tail); and after the input stops the tail ends in exact zeros (the send bus idles on it).
 */
static void verb_burst(struct fx_verb *s, float smear, float decay, int ms, float amp, double *win,
		       int nwin, float *peak)
{
	static float l[N], r[N];
	uint32_t rng = 99u;
	int nb = N >> fx_hs, per = 5; /* blocks a 10 ms window */

	fx_verb_init(s);
	s->smear = smear;
	s->decay = decay;
	s->tone = 1.0f;
	s->time = 0.5f; /* 60 ms x 2^1.535 = 174 ms */
	s->wet_only = true;
	for (int b = 0; b < nwin * per; b++) {
		for (int i = 0; i < nb; i++) {
			l[i] = r[i] = b < ms / 2 ? amp * ((float)(fx_rng(&rng) >> 8) * (1.0f / 256.0f) - 32768.0f) : 0.0f;
		}
		fx_verb_set(s, 1.0f);
		fx_verb_run(s, l, r, nb);
		for (int i = 0; i < nb; i++) {
			win[b / per] += ((double)l[i] * l[i] + (double)r[i] * r[i]) * (double)(1 << fx_hs);
		}
	}
	*peak = s->peak;
}

static void test_verb(void)
{
	static struct fx_verb s;
	enum { NW = 1200 }; /* 12 s */
	static double dry[NW], wet[NW];
	float pk;

	for (int hs = 0; hs < 2; hs++) {
		fx_hs = (uint8_t)hs;
		memset(dry, 0, sizeof(dry));
		memset(wet, 0, sizeof(wet));
		verb_burst(&s, 0.0f, 0.6f, 2, 0.5f, dry, NW, &pk);
		CHECK(pk == 0.0f); /* the tail ended: zeros, not a limit cycle */
		/* the repeats: windows 17 and 34-35 (174, 348 ms), silence between (windows 3-15, 20-32) */
		double e1 = dry[16] + dry[17] + dry[18], e2 = dry[33] + dry[34] + dry[35] + dry[36], gap = 0.0;

		for (int w = 3; w < 33; w++) {
			gap += w < 16 || w > 19 ? dry[w] : 0.0;
		}
		double fb = sqrt(e2 / e1);

		printf("  echo-verb %d kHz: plain repeats, 2nd / 1st %.2f (feedback 0.63), between %.1f dB\n",
		       hs ? 24 : 48, fb, 10.0 * log10((gap + 1e-9) / e1));
		CHECK(e1 > 1e6 && dry[2] + dry[10] < 1e-6 * e1); /* nothing before the first repeat */
		CHECK(fb > 0.35 && fb < 0.7);                    /* the feedback, less the loop's low-pass */
		CHECK(gap < 1e-3 * e1);
		verb_burst(&s, 1.0f, 0.6f, 2, 0.5f, wet, NW, &pk);
		CHECK(pk == 0.0f);
		gap = 0.0;
		for (int w = 20; w < 33; w++) {
			gap += wet[w];
		}
		double all = 0.0, late = 0.0, dall = 0.0, dlate = 0.0;

		for (int w = 0; w < NW; w++) {
			all += wet[w];
			dall += dry[w];
			late += w >= 100 ? wet[w] : 0.0;
			dlate += w >= 100 ? dry[w] : 0.0;
		}
		printf("  echo-verb %d kHz: smeared, between the repeats %.1f dB of the wet, after 1 s %.1f dB "
		       "(plain %.1f)\n", hs ? 24 : 48, 10.0 * log10(gap / all), 10.0 * log10((late + 1e-9) / all),
		       10.0 * log10((dlate + 1e-9) / dall));
		CHECK(gap > 0.02 * all); /* the repeats smear into a tail */
		CHECK(all > 0.25 * dall && all < 4.0 * dall); /* allpasses: the energy stays */
		memset(wet, 0, sizeof(wet));
		verb_burst(&s, 1.0f, 1.0f, 20, 0.5f, wet, NW, &pk); /* the top: a long tail, bounded, fading */
		late = all = 0.0;
		for (int w = 0; w < NW; w++) {
			all += wet[w];
			late += w >= 200 ? wet[w] : 0.0;
		}
		printf("  echo-verb %d kHz: decay and smear at the top, after 2 s %.1f dB of the wet\n",
		       hs ? 24 : 48, 10.0 * log10((late + 1e-9) / all));
		CHECK(late > 1e-3 * all && wet[NW - 1] < 0.1 * wet[200] && wet[NW - 1] < 1e-3 * wet[20]);
		memset(wet, 0, sizeof(wet));
		verb_burst(&s, 1.0f, 1.0f, 20, 0.01f, wet, NW, &pk); /* a quiet one: it ends in zeros too */
		CHECK(wet[40] > 0.0 && pk == 0.0f);
		memset(wet, 0, sizeof(wet));
		verb_burst(&s, 0.6f, 1.0f, 20, 0.01f, wet, NW, &pk);
		CHECK(wet[40] > 0.0 && pk == 0.0f);
	}
	fx_hs = 0;
}

/* Duck: key on at 0, off at 200 ms; the gain's attack and release. */
static void test_duck(void)
{
	static struct fx_duck d;
	static float l[N], r[N], key[N];
	double g5 = 0, g150 = 0, g220 = 0, g700 = 0;

	fx_duck_init(&d);
	d.depth = 0.5f;
	d.rel = 0.3f; /* 20 x 2^(4.64 x 0.3) = 52 ms */
	for (int b = 0; b < 400; b++) {
		for (int i = 0; i < N; i++) {
			key[i] = b < 100 ? (float)(8000.0 * sin(PI2 * 100.0 * (b * N + i) / 48000.0)) : 0.0f;
			l[i] = r[i] = 10000.0f;
		}
		fx_duck_set(&d, 1.0f);
		fx_duck_run(&d, key, 0.0f, 0.0f, l, r, N);
		double g = l[N - 1] / 10000.0;

		g5 = b == 2 ? g : g5;      /* 6 ms */
		g150 = b == 75 ? g : g150; /* 152 ms */
		g220 = b == 110 ? g : g220; /* 22 ms after the key stops */
		g700 = b == 350 ? g : g700;
	}
	printf("  duck: gain %.2f at 6 ms, %.2f held, %.2f 22 ms after, %.2f at 500 ms after\n",
	       g5, g150, g220, g700);
	CHECK(g5 < 0.55 && g150 < 0.6 && g220 < 0.9 && g700 > 0.99);
	/* pump: the dip on the beat, gone by the release fraction */
	fx_duck_init(&d);
	d.depth = 1.0f;
	d.rel = 0.5f; /* back by 0.5 of the beat */
	for (int i = 0; i < N; i++) {
		l[i] = r[i] = 10000.0f;
	}
	fx_duck_set(&d, 1.0f);
	fx_duck_set(&d, 1.0f);
	fx_duck_run(&d, NULL, 0.0f, 0.01f, l, r, N);
	CHECK(l[7] < 100.0f); /* the gain ramps per 8 frames */
	for (int i = 0; i < N; i++) {
		l[i] = r[i] = 10000.0f;
	}
	fx_duck_run(&d, NULL, 0.6f, 0.61f, l, r, N);
	CHECK(l[N - 1] == 10000.0f);
	printf("  duck pump: %.0f on the beat, unity past the release\n", 0.0);
}

/* The tape stop curve: (1 - t / T)^c, c 1 .. 3 (default 1.8). */
static void test_pow(void)
{
	double worst = 0.0;

	for (int i = 0; i <= 1000; i++) {
		double x = i / 1000.0;

		for (double c = 1.0; c <= 3.0; c += 0.4) {
			double e = fabs((double)fx_pow((float)x, (float)c) - pow(x, c));

			worst = e > worst ? e : worst;
		}
	}
	printf("  tape curve: fx_pow worst error %.2g\n", worst);
	CHECK(worst < 1e-4);
	CHECK(fx_pow(0.0f, 1.8f) == 0.0f && fx_pow(1.0f, 1.8f) == 1.0f);
}

/* ---- extremes, denormals, cycles ---- */

static struct fx_color C;
static struct fx_verb S;
static struct fx_wah W;
static struct fx_duck D;

static int bad_val(const float *x, float lim)
{
	int bad = 0;

	for (int i = 0; i < N; i++) {
		bad += !isfinite(x[i]) || fabsf(x[i]) > lim ||
		       (x[i] != 0.0f && fpclassify(x[i]) == FP_SUBNORMAL);
	}
	return bad;
}

/* Effect id e for blocks: square + noise at full scale, then silence. */
static int extreme(int e, int blocks, float knob, float lim)
{
	static float l[N], r[N], key[N];
	uint32_t rng = 12345u;
	int bad = 0;

	fx_filter_init(&F);
	fx_color_init(&C, 7u);
	fx_verb_init(&S);
	fx_wah_init(&W);
	fx_duck_init(&D);
	F.f1 = F.f2 = F.lfo_d = F.lfo_r = F.sw = knob;
	F.mix = 1.0f;
	F.mode = (uint8_t)(e % 3);
	F.dj = knob > 0.5f ? 1.0f : -1.0f;
	C.drive = C.wow = C.crush = knob;
	C.tone = 1.0f - knob;
	S.decay = S.smear = S.time = S.tone = knob;
	W.sens = W.range = W.q = knob;
	W.mode = knob;
	D.depth = D.rel = knob;
	for (int b = 0; b < blocks; b++) {
		bool on = b < blocks / 2;

		for (int i = 0; i < N; i++) {
			float z = (float)(fx_rng(&rng) >> 8) * (1.0f / 8388608.0f) - 1.0f;

			l[i] = on ? (((b * N + i) / 40) & 1 ? 32767.0f : -32768.0f) * 0.7f + 9000.0f * z : 0.0f;
			r[i] = on ? -l[i] : 0.0f;
			key[i] = l[i];
		}
		float lfo = (float)(b % 500) / 500.0f;

		switch (e) {
		case 0: case 1: case 2:
			fx_filter_set(&F, lfo, 1.0f);
			fx_filter_run(&F, l, r, N);
			break;
		case 3:
			fx_color_set(&C, 1.0f);
			fx_color_run(&C, l, r, N);
			break;
		case 4:
			S.time = b & 64 ? knob : 1.0f - knob; /* the delay gliding */
			fx_verb_set(&S, 1.0f);
			fx_verb_run(&S, l, r, N);
			break;
		case 5:
			fx_wah_set(&W, lfo, 1.0f);
			fx_wah_run(&W, l, r, N);
			break;
		default:
			fx_duck_set(&D, 1.0f);
			fx_duck_run(&D, key, lfo, lfo + 0.002f, l, r, N);
			break;
		}
		bad += bad_val(l, lim) + bad_val(r, lim);
	}
	return bad;
}

/* The color's noise: as loud as the sound (10 dB up for 10 dB), silent after it. */
static void test_color_noise(void)
{
	static struct fx_color A, B;
	static float l[N], r[N], l2[N], r2[N];
	double e[2] = {0.0, 0.0};
	int tail = 0;

	for (int pass = 0; pass < 2; pass++) {
		float amp = pass ? 9486.8f : 3000.0f; /* +10 dB */

		fx_color_init(&A, 7u);
		fx_color_init(&B, 7u);
		A.noise = 1.0f;
		for (int b = 0; b < 400; b++) {
			for (int i = 0; i < N; i++) {
				l[i] = r[i] = l2[i] = r2[i] = b < 200 ? amp * (float)sin(PI2 * 220.0 * (b * N + i) / 48000.0) : 0.0f;
			}
			fx_color_set(&A, 1.0f);
			fx_color_run(&A, l, r, N);
			fx_color_set(&B, 1.0f);
			fx_color_run(&B, l2, r2, N);
			for (int i = 0; i < N; i++) {
				double d = (double)l[i] - l2[i];

				e[pass] += b >= 50 && b < 200 ? d * d : 0.0;
				tail += b >= 380 && fabs(d) > 0.1; /* (-60 dB after 200 ms, -100 by 360) */
			}
		}
	}
	double rms0 = sqrt(e[0] / (150.0 * N)), up = db(sqrt(e[1] / e[0]));

	CHECK(rms0 > 3000.0 * 0.15 && rms0 < 3000.0 * 0.6); /* about 8 dB under the sine */
	CHECK(fabs(up - 10.0) < 1.0);
	CHECK(tail == 0);
}

static void test_extremes(void)
{
	static const char *name[] = {"filter lp/hp", "filter scoop", "filter mids", "color",
				     "echo-verb", "auto-wah", "duck"};
	static const float lim[] = {16 * 32768.0f, 4 * 32768.0f, 4 * 32768.0f, 2 * 32768.0f,
				    2 * 32768.0f, 16 * 32768.0f, 32768.0f};
	int all = 0;

	for (int e = 0; e < 7; e++) {
		for (int k = 0; k <= 4; k++) {
			int bad = extreme(e, 3000, (float)k / 4.0f, lim[e]);

			if (bad) {
				printf("FAIL extreme %s knob %.2f: %d bad samples\n", name[e], k / 4.0, bad);
			}
			CHECK(bad == 0);
			all++;
		}
	}
	printf("  extremes: %d effect x setting runs, finite, bounded, no denormals\n", all);
}

/* ---- split ---- */

static struct fx_split P;

/* Steady-state gain (dB) at hz of the split at blend b: lows + (1 - b) highs (aligned d) +
 * b highs through a color at drive 0, wow 0 (color) or nothing; dB of the last half.
 */
static double split_gain(int xo, double hz, float b, bool color, int d)
{
	static float l[N], r[N], cbuf[2][FX_ALIGN + N];
	double in = 0.0, out = 0.0;
	int blocks = hz < 100.0 ? 1200 : 300;

	fx_split_init(&P);
	fx_split_set(&P, xo, 150.0f);
	P.d = P.d0 = (uint8_t)d;
	fx_color_init(&C, 1u);
	C.drive = C.wow = C.crush = 0.0f;
	C.tone = C.mix = 1.0f;
	for (int k = 0; k < blocks; k++) {
		double e = 0.0;

		for (int i = 0; i < N; i++) {
			l[i] = r[i] = (float)(1000.0 * sin(PI2 * hz * (k * N + i) / 48000.0));
			e += (double)l[i] * l[i];
		}
		fx_split_pre(&P, l, r, cbuf[0] + FX_ALIGN, cbuf[1] + FX_ALIGN, b, b, N);
		if (color) {
			fx_color_set(&C, 1.0f);
			fx_color_run(&C, l, r, N);
		}
		fx_split_post(&P, l, r, cbuf[0] + FX_ALIGN, cbuf[1] + FX_ALIGN, b, b, N);
		if (k >= blocks / 2) {
			in += e;
			for (int i = 0; i < N; i++) {
				out += (double)l[i] * l[i];
			}
		}
	}
	return 10.0 * log10(out / in);
}

static void test_split(void)
{
	double worst[3] = {0.0, 0.0, 0.0};

	CHECK(fabs(fx_split_hz(0) - 40.0) < 0.01 && fabs(fx_split_hz(255) - 2000.0) < 0.5);
	CHECK(fabs(fx_split_hz(86) - 150.0) < 3.0); /* the default crossover */
	for (int xo = FX_XO_LR2; xo <= FX_XO_LR4; xo++) {
		for (double hz = 20.0; hz <= 20000.0; hz *= 1.12) { /* LP + HP: flat */
			double g = split_gain(xo, hz, 1.0f, false, 0);

			worst[xo - 1] = fabs(g) > worst[xo - 1] ? fabs(g) : worst[xo - 1];
		}
		CHECK(worst[xo - 1] <= 0.1);
		double fc = split_gain(xo, 150.0, 1.0f, true, 1);  /* a color on the highs, aligned */
		double un = split_gain(xo, 150.0, 1.0f, true, 0);

		CHECK(fabs(fc) <= 0.5);
		printf("  split %s: lows + highs within %.4f dB 20 Hz-20 kHz; with a color, at fc "
		       "%+.3f dB aligned (%+.3f unaligned)\n", xo == FX_XO_LR2 ? "lr2" : "lr4",
		       worst[xo - 1], fc, un);
	}
	for (double hz = 40.0; hz <= 20000.0; hz *= 1.12) { /* blend 0.5, no crossover, a color */
		double g = split_gain(FX_XO_OFF, hz, 0.5f, true, 1);

		worst[2] = fabs(g) > worst[2] ? fabs(g) : worst[2];
	}
	double comb = split_gain(FX_XO_OFF, 20000.0, 0.5f, true, 0);

	CHECK(worst[2] <= 0.5 && comb < -3.0);
	printf("  split blend 0.5 + color: aligned within %.3f dB 40 Hz-20 kHz (unaligned %.1f dB "
	       "at 20 kHz)\n", worst[2], comb);
}

/* ---- whammy / harmonizer ---- */

static struct fx_shift H;

/* The knob (u8) whose interval is st semitones. */
static float st_knob(int st)
{
	int u = st >= 0 ? 128 + (int)lround(st * 127.0 / 24.0) : 128 + (int)lround(st * 128.0 / 24.0);

	return (float)u / 255.0f;
}

/* The frequency of x over n frames from its rising zero crossings (linear interpolation). */
static double zc_freq(const float *x, int n)
{
	double first = -1.0, last = 0.0;
	int cnt = 0;

	for (int i = 1; i < n; i++) {
		if (x[i - 1] < 0.0f && x[i] >= 0.0f) {
			double t = i - 1 + x[i - 1] / (double)(x[i - 1] - x[i]);

			first = first < 0.0 ? t : first;
			last = t;
			cnt++;
		}
	}
	return cnt > 1 ? (cnt - 1) * 48000.0 / (last - first) : 0.0;
}

/* A sine at hz through the shifter at st semitones (shifted only); the last second's pitch. */
static double shift_cents(int st, double hz)
{
	static float y[48000];
	float l[N], r[N];

	fx_shift_init(&H);
	H.bend = st_knob(st);
	H.mix = 0.0f;
	for (int b = 0; b < 1000; b++) {
		for (int i = 0; i < N; i++) {
			l[i] = r[i] = (float)(10000.0 * sin(PI2 * hz * (b * N + i) / 48000.0));
		}
		fx_shift_set(&H, 1.0f);
		fx_shift_run(&H, l, r, N);
		if (b >= 500) {
			memcpy(y + (b - 500) * N, l, sizeof(l));
		}
	}
	return 1200.0 * log2(zc_freq(y, 48000) / (hz * pow(2.0, st / 12.0)));
}

/* Fixed intervals within 5 cents. The tone's period divides the 30 ms window (200 Hz: 6 per
 * window), so the taps' crossfades add no beating of their own: this measures the shift ratio.
 * The harmonizer: dry + 2 copies; the glide; the knob mappings.
 */
static void test_shift(void)
{
	static const int iv[] = {3, 4, 5, 7, 12, -12, -5, 24, -24};
	double worst = 0.0;

	for (size_t i = 0; i < sizeof(iv) / sizeof(iv[0]); i++) {
		CHECK(fx_shift_st(st_knob(iv[i])) == (float)iv[i]);
		double c = shift_cents(iv[i], 200.0);

		worst = fabs(c) > worst ? fabs(c) : worst;
	}
	CHECK(worst < 5.0);
	CHECK(fx_shift_st(128.0f / 255.0f) == 0.0f && fx_shift_iv2(0.0f) == 0);
	CHECK(fx_shift_iv2(1.0f) == -12 && fx_shift_iv2(4.5f / 7.0f) == 7);
	/* glide: 0 -> +12 at f2 = 0.25 (250 ms): a one-pole on the semitones */
	float l[N] = {0}, r[N] = {0};

	fx_shift_init(&H);
	H.glide = 0.25f;
	fx_shift_set(&H, 1.0f);
	H.bend = st_knob(12);
	for (int b = 0; b < 125; b++) { /* 250 ms */
		fx_shift_set(&H, 1.0f);
		fx_shift_run(&H, l, r, N);
	}
	CHECK(fabs(H.st - 12.0 * (1.0 - exp(-1.0))) < 0.1);
	for (int b = 0; b < 2000; b++) {
		fx_shift_set(&H, 1.0f);
	}
	CHECK(H.st == 12.0f);
	printf("  whammy: 9 fixed intervals within %.2f cents (200 Hz), glide one-pole 250 ms\n", worst);
}

/* ---- granular ---- */

static struct fx_grain G;

static void grain_knobs(struct fx_grain *g)
{
	g->speed = 192.0f / 255.0f; /* 1 */
	g->pitch = 128.0f / 255.0f;
	g->size = 0.5f;             /* 100 ms */
	g->spread = 0.2f;
	g->fb = 0.0f;
	g->tone = 128.0f / 255.0f;  /* open */
	g->mix = 1.0f;              /* wet only */
	g->tex = 0;
}

/* Frames a block at the current rate. */
static int gn(void)
{
	return fx_hs ? N / 2 : N;
}

/* A sine (hz) block b into l, r (the current rate). */
static void sine_blk(float *l, float *r, double hz, int b)
{
	for (int i = 0; i < gn(); i++) {
		l[i] = r[i] = (float)(8000.0 * sin(PI2 * hz * (b * gn() + i) / (48000 >> fx_hs)));
	}
}

/* The largest sample step of a block (left), carried over blocks. */
static float step_max(const float *l, float *prev)
{
	float m = 0.0f;

	for (int i = 0; i < gn(); i++) {
		m = fabsf(l[i] - *prev) > m ? fabsf(l[i] - *prev) : m;
		*prev = l[i];
	}
	return m;
}

/* One block of G: set, write unless frozen, run. */
static void grain_blk(float *l, float *r)
{
	fx_grain_set(&G, 1.0f);
	if (!G.frozen) {
		fx_grain_write(&G, l, r, gn());
	}
	fx_grain_run(&G, l, r, gn());
}

/* G at the current rate on noise for `in` seconds, then silence, `secs` in all: per 20 ms
 * window w the output's power gp[w] and its first difference's gd[w] (the brightness). The
 * noise has the same density at either rate (rms ~7,500 at 24 kHz); lp: white, one-pole
 * low-passed at 2 kHz, or at 400 Hz. Returns the windows.
 */
#define GW_MAX 1500
static double gp[GW_MAX], gd[GW_MAX];

static int grain_play(double in, double secs, uint32_t seed, int lp)
{
	int fs = 48000 >> fx_hs, wl = fs / 50, frames = (int)(secs * fs), nw = frames / wl;
	uint32_t rng = seed;
	float l[N] = {0}, r[N] = {0}, pl = 0.0f, z1 = 0.0f;

	memset(gp, 0, sizeof(gp));
	memset(gd, 0, sizeof(gd));
	for (int f = 0; f < nw * wl; f += gn()) {
		for (int i = 0; i < gn(); i++) {
			float z = (fx_hs ? 13000.0f : 18385.0f) * ((float)(fx_rng(&rng) >> 8) * (1.0f / 8388608.0f) - 1.0f);

			static const float a[3][2] = {{1.0f, 1.0f}, {0.230f, 0.408f}, {0.051f, 0.100f}};

			z1 += a[lp][fx_hs] * (z - z1); /* white, one-pole 2 kHz, 400 Hz */
			l[i] = r[i] = f + i < in * fs ? (lp ? 1.5f * (float)lp * z1 : z1) : 0.0f;
		}
		grain_blk(l, r);
		for (int i = 0; i < gn(); i++) {
			int w = (f + i) / wl;

			gp[w] += 0.5 * ((double)l[i] * l[i] + (double)r[i] * r[i]) / wl;
			gd[w] += (double)(l[i] - pl) * (l[i] - pl) / wl;
			pl = l[i];
		}
	}
	return nw;
}

static double pdb(double p)
{
	return 10.0 * log10(p > 1e-12 ? p : 1e-12);
}

/* Mean power over windows [a, b). */
static double gmean(const double *p, int a, int b)
{
	double s = 0.0;

	for (int w = a; w < b; w++) {
		s += p[w];
	}
	return s / (b - a);
}

/* Live, freeze, recapture on a sine: the fill lands exactly one window length after it starts,
 * no step beyond the held cloud's own; a frozen window keeps its samples; frozen for 10 minutes:
 * the level holds, finite, no denormals; a cleared window is silence; extremes.
 */
static void test_grain(void)
{
	float l[N], r[N], prev = 0.0f, held = 0.0f, moving = 0.0f;
	int b = 0, land = -1;

	fx_grain_init(&G, 99u);
	grain_knobs(&G);
	for (int k = 0; k < 100; k++) { /* a cleared window is silence */
		memset(l, 0, sizeof(l));
		memset(r, 0, sizeof(r));
		G.frozen = true;
		grain_blk(l, r);
		CHECK(bad_val(l, 0.0f) == 0 && bad_val(r, 0.0f) == 0);
	}
	G.frozen = false;
	for (; b < 600; b++) { /* live */
		sine_blk(l, r, 220.0, b);
		grain_blk(l, r);
	}
	G.frozen = true;
	static int16_t keep[FX_GRAIN_WIN + 2];

	memcpy(keep, G.buf, sizeof(keep));
	for (; b < 1200; b++) { /* frozen: the input is another tone, unheard */
		sine_blk(l, r, 330.0, b);
		grain_blk(l, r);
		float m = step_max(l, &prev);

		held = b > 700 && m > held ? m : held;
	}
	CHECK(memcmp(keep, G.buf, sizeof(keep)) == 0);
	fx_grain_recap(&G);
	int rb = b;
	uint32_t w0 = G.w;

	for (; b < 2000; b++) { /* recapture from the 330 Hz tone */
		sine_blk(l, r, 330.0, b);
		bool was = G.fill != 0;

		grain_blk(l, r);
		if (was && !G.fill) {
			land = b;
		}
		float m = step_max(l, &prev);

		moving = m > moving ? m : moving;
	}
	CHECK(land == rb + FX_GRAIN_LEN / FX_GRAIN_BLK - 1); /* 24,576 samples = 512 blocks */
	CHECK(G.frozen && G.w == w0 && G.xg == 1.0f);
	float held2 = 0.0f;

	for (; b < 2600; b++) { /* the held level on the 330 Hz steps: the same tone frozen */
		grain_blk(l, r);
		float m = step_max(l, &prev);

		held2 = m > held2 ? m : held2;
	}
	float lim = (held > held2 ? held : held2) * 1.25f + 50.0f;

	CHECK(moving <= lim);
	printf("  granular: recapture lands after 24576 samples (block %d), step %.0f moving / %.0f held\n",
	       land, moving, lim);
	/* 10 minutes frozen: level of the first vs the last minute, finite, no denormals */
	double e0 = 0.0, e1 = 0.0;
	int bad = 0, per_min = 60 * 48000 / N;

	for (int k = 0; k < 10 * per_min; k++) {
		memset(l, 0, sizeof(l));
		memset(r, 0, sizeof(r));
		grain_blk(l, r);
		bad += bad_val(l, 4 * 32768.0f) + bad_val(r, 4 * 32768.0f);
		for (int i = 0; i < N; i++) {
			e0 += k < per_min ? (double)l[i] * l[i] : 0.0;
			e1 += k >= 9 * per_min ? (double)l[i] * l[i] : 0.0;
		}
	}
	double drift = 10.0 * log10(e1 / e0);

	CHECK(bad == 0 && fabs(drift) < 0.5 && G.c >= 0.0f && G.c < (float)FX_GRAIN_LEN);
	printf("  granular: 10 min frozen, level drift %+.3f dB, finite, no denormals\n", drift);
	/* the window: the mono sum of a frame pair at 48 kHz, one frame at 24 kHz, mu-law */
	for (int hs = 0; hs < 2; hs++) {
		const uint8_t *wb = (const uint8_t *)G.buf;

		fx_hs = (uint8_t)hs;
		fx_grain_reset(&G);
		grain_knobs(&G);
		fx_grain_set(&G, 1.0f);
		for (int i = 0; i < N; i++) {
			l[i] = 1000.0f;
			r[i] = 3000.0f;
		}
		l[1] = hs ? l[1] : 5000.0f; /* sample 1: 2000 at either rate */
		r[0] = -20000.0f;           /* sample 0: (1000 - 20000) / 2 = -9500, or 48 kHz: -2750 */
		fx_grain_write(&G, l, r, gn());
		/* soft-saturated (2000 -> 1998), mu-law: segment 4 mantissa 0; -9381: sign, 6, 2; -2747 */
		CHECK(G.w == FX_GRAIN_BLK && wb[1] == 0x40u && wb[FX_GRAIN_LEN] == wb[0]);
		CHECK(wb[0] == (hs ? 0xE2u : 0xC6u));
	}
	fx_hs = 0;
	/* extremes: every knob 0 / 1, square + noise in, live / frozen / recapturing, both rates */
	int ext = 0;

	for (int k = 0; k <= 19; k++) { /* 5-9: every texture field at its top, or halfway */
		static const uint8_t tex[10] = {0, 0, 0, 0, 0, 0xFF, 0xAA, 0xFF, 0x55, 0xFF};
		uint32_t rng = 7u;

		fx_hs = (uint8_t)(k >= 10);
		fx_grain_reset(&G);
		G.tex = tex[k % 10];
		G.speed = G.pitch = G.size = G.spread = G.fb = G.tone = G.mix = (float)(k % 5) / 4.0f;
		G.fb = k % 5 == 3 ? 0.96f : G.fb;
		G.vs = k % 10 == 4 ? 0.5f : 1.0f;
		for (int j = 0; j < 3000; j++) {
			for (int i = 0; i < N; i++) {
				float z = (float)(fx_rng(&rng) >> 8) * (1.0f / 8388608.0f) - 1.0f;

				l[i] = (((j * N + i) / 40) & 1 ? 32767.0f : -32768.0f) * 0.7f + 9000.0f * z;
				r[i] = -l[i];
			}
			G.frozen = j == 1000 ? true : G.frozen;
			if (j == 2000) {
				fx_grain_recap(&G);
			}
			grain_blk(l, r);
			bad += bad_val(l, 4 * 32768.0f) + bad_val(r, 4 * 32768.0f);
		}
		ext++;
	}
	fx_hs = 0;
	CHECK(bad == 0);
	printf("  granular: %d extreme settings (live, frozen, recapturing, 48 / 24 kHz), finite, bounded\n", ext);
}

/* The cloud: (a) at the macro's top a 1 s burst rings on for seconds, smoothly; (b) a freeze
 * hold keeps its level with no input; (c) the default is clearly not the dry signal; (d) the
 * same at 24 kHz; (e) tone darkens / brightens the loop.
 */
static void test_grain_cloud(void)
{
	double peak[2], tail[2], jump[2];

	for (int hs = 0; hs < 2; hs++) { /* (a), (d) */
		fx_hs = (uint8_t)hs;
		fx_grain_init(&G, 5u);
		grain_knobs(&G);
		G.size = 0.9f;
		G.spread = 0.9f;
		G.fb = 0.92f;
		int nw = grain_play(1.0, 5.0, 77u, 1);

		peak[hs] = -200.0;
		jump[hs] = 0.0;
		for (int w = 0; w < nw; w++) {
			peak[hs] = pdb(gp[w]) > peak[hs] ? pdb(gp[w]) : peak[hs];
		}
		for (int w = 60; w + 1 < nw; w++) { /* the tail, from 1.2 s */
			double d = fabs(pdb(gp[w + 1]) - pdb(gp[w]));

			jump[hs] = d > jump[hs] ? d : jump[hs];
		}
		tail[hs] = pdb(gmean(gp, 195, 205)); /* 3 s after the input stopped */
		CHECK(tail[hs] > peak[hs] - 12.0 && peak[hs] < 90.3 && jump[hs] < 3.2);
	}
	CHECK(fabs(peak[0] - peak[1]) < 3.0 && fabs(tail[0] - tail[1]) < 4.0);
	printf("  granular cloud: a 1 s burst, 3 s later %.1f dB under its peak (24 kHz: %.1f), "
	       "the largest 20 ms step %.2f dB (%.2f)\n", peak[0] - tail[0], peak[1] - tail[1], jump[0],
	       jump[1]);

	/* (b) freeze hold: 1 s live, then feedback at the top and 20 s of silence */
	fx_hs = 0;
	fx_grain_init(&G, 6u);
	grain_knobs(&G);
	G.size = 0.7f;
	G.spread = 0.6f;
	G.fb = 0.5f;
	grain_play(1.0, 1.0, 78u, 0);
	static int16_t keep[FX_GRAIN_WIN + 2];

	memcpy(keep, G.buf, sizeof(keep));
	G.fb = 1.0f;
	int nw = grain_play(0.0, 20.0, 79u, 0);
	double h0 = pdb(gmean(gp, 25, 75)), h1 = pdb(gmean(gp, nw - 50, nw));

	CHECK(memcmp(keep, G.buf, sizeof(keep)) == 0 && fabs(h1 - h0) < 3.0 && h1 > 60.0);
	printf("  granular hold: 20 s without input, %.1f -> %.1f dB, the window untouched\n", h0, h1);

	/* (c) the default (engine.c fx_def) on noise: out - in */
	fx_grain_init(&G, 7u);
	G.speed = 192.0f / 255.0f;
	G.pitch = 128.0f / 255.0f;
	G.size = 138.0f / 255.0f;
	G.spread = 89.0f / 255.0f;
	G.fb = 64.0f / 255.0f;
	G.tone = 128.0f / 255.0f;
	G.mix = 153.0f / 255.0f;
	uint32_t rng = 80u;
	double din = 0.0, dd = 0.0;

	for (int b = 0; b < 2000; b++) {
		float l[N], r[N], x[N];

		for (int i = 0; i < N; i++) {
			x[i] = l[i] = r[i] = 13000.0f * ((float)(fx_rng(&rng) >> 8) * (1.0f / 8388608.0f) - 1.0f);
		}
		grain_blk(l, r);
		for (int i = 0; b >= 500 && i < N; i++) {
			din += (double)x[i] * x[i];
			dd += (double)(l[i] - x[i]) * (l[i] - x[i]);
		}
	}
	CHECK(pdb(dd / din) > -6.0);
	printf("  granular default: wet - dry %.1f dB of the dry\n", pdb(dd / din));

	/* (e) tone: the loop's brightness (output difference over output power) in the tail;
	 * the low-pass on white noise, the high-pass on noise low-passed at 400 Hz
	 */
	double br[2][2];

	for (int t = 0; t < 4; t++) {
		fx_grain_init(&G, 8u);
		grain_knobs(&G);
		G.spread = 0.5f;
		G.fb = 0.85f;
		G.tone = t & 1 ? (t < 2 ? 0.1f : 0.9f) : 128.0f / 255.0f;
		grain_play(0.5, 2.5, 81u, t >= 2 ? 2 : 0);
		br[t >> 1][t & 1] = gmean(gd, 80, 125) / gmean(gp, 80, 125);
	}
	CHECK(br[0][1] < 0.5 * br[0][0] && br[1][1] > 2.0 * br[1][0]);
	printf("  granular tone: loop brightness %.1f dB at 0.1, %+.1f dB at 0.9 against open\n",
	       pdb(br[0][1] / br[0][0]), pdb(br[1][1] / br[1][0]));
}

/* Keep (sound on sound): what the window held a turn ago stays under the input at equal power.
 * 60 s of loud noise at the top of keep, alone and with the feedback at its top: the window's
 * level stays near the input's (alone: at or under it) and nothing leaves the range.
 * Then no input: the window empties to zeros (keep is below 1 a turn, and darker each turn).
 */
static void test_grain_keep(void)
{
	for (int t = 0; t < 4; t++) { /* either rate; keep alone, then with the feedback at its top */
		uint32_t rng = 90u + (uint32_t)t;
		double pin = 0.0, pw = 0.0;
		float top = 0.0f, fb = t & 1 ? 0.95f : 0.0f, z1 = 0.0f;
		int bad = 0, turns = 0;

		fx_hs = (uint8_t)(t >> 1);
		fx_grain_init(&G, 9u);
		grain_knobs(&G);
		fx_grain_set(&G, 1.0f);
		CHECK(G.kg == 0.0f); /* off: the write is the one before keep */
		G.keep = 1.0f;
		G.fb = fb;
		G.size = 0.9f;
		G.spread = 0.78f;
		for (int b = 0; b < 30000; b++) { /* 60 s */
			float l[N], r[N];

			for (int i = 0; i < gn(); i++) {
				z1 += (fx_hs ? 0.2f : 0.1f) * /* noise low-passed near 800 Hz, peaks near full scale */
				      (100000.0f * ((float)(fx_rng(&rng) >> 8) * (1.0f / 8388608.0f) - 1.0f) - z1);
				l[i] = r[i] = z1;
				pin += b >= 29000 ? (double)l[i] * l[i] : 0.0;
			}
			grain_blk(l, r);
			for (int i = 0; i < gn(); i++) {
				top = fabsf(l[i]) > top ? fabsf(l[i]) : top;
				bad += !(fabsf(l[i]) < 1e6f) || !(fabsf(r[i]) < 1e6f);
			}
			bad += !(fabsf(G.kz) <= 32768.0f);
		}
		for (int i = 0; i < FX_GRAIN_LEN; i++) {
			double v = fx_mu_dec[((const uint8_t *)G.buf)[i]];

			pw += v * v;
		}
		pin /= 1000.0 * gn();
		pw /= FX_GRAIN_LEN;
		CHECK(bad == 0 && G.kg > 0.97f && G.kg < 0.98f && G.kin > 0.2f && top < 4.0f * 32768.0f);
		CHECK(pdb(pw / pin) > (fb > 0.0f ? -3.0 : -8.0) && pdb(pw / pin) < (fb > 0.0f ? 12.0 : 1.0));
		printf("  granular keep at %d Hz, feedback %.2f: 60 s of loud noise, the window %+.1f dB against the input, the grains' peak %.0f\n",
		       48000 >> fx_hs, (double)fb, pdb(pw / pin), (double)top);
		G.fb = 0.0f; /* the window alone: no input, each turn 0.975 of the last at most, and darker */
		for (int z = 1; z && turns < 200; turns++) {
			for (int b = 0; b < FX_GRAIN_LEN / FX_GRAIN_BLK; b++) {
				float l[N] = {0}, r[N] = {0};

				grain_blk(l, r);
			}
			z = 0;
			for (int i = 0; i < FX_GRAIN_LEN; i++) {
				z |= ((const uint8_t *)G.buf)[i] & 0x7F;
			}
		}
		CHECK(turns < 200 && G.kz == 0.0f);
		printf("  granular keep: with no input the window is all zeros after %d turns (%.0f s)\n", turns, turns * 1.024);
	}
	fx_hs = 0;
}

/* ---- granular safety and texture ---- */

struct spawn {
	float gl, gr;
	uint32_t inc;
	bool rev;
};

static int sp_n, sp_all, sp_dir_bad, sp_head_bad;
static struct spawn sp_got[4096];

/* b blocks of G live on a sine into out (may be NULL); every new grain into sp_got; a grain
 * alive over a whole block must move n x its step its way (sp_dir_bad), and every grain's read
 * sample stays 50+ samples from the write head and the oldest sample (sp_head_bad).
 */
static void tex_run(int blocks, float *outl, float *outr)
{
	float l[N], r[N];
	uint32_t left[FX_GRAIN_N], pos[FX_GRAIN_N], nq = (uint32_t)FX_GRAIN_LEN << 16;

	for (int k = 0; k < FX_GRAIN_N; k++) {
		left[k] = G.g[k].left;
		pos[k] = G.g[k].pos;
	}
	for (int b = 0; b < blocks; b++) {
		sine_blk(l, r, 220.0, b);
		for (int i = 0; i < gn(); i++) { /* in phase: the mono window keeps it */
			r[i] = l[i];
		}
		grain_blk(l, r);
		if (outl) {
			memcpy(outl + b * N, l, sizeof(l));
			memcpy(outr + b * N, r, sizeof(r));
		}
		for (int k = 0; k < FX_GRAIN_N; k++) {
			const struct fx_grain_v *v = &G.g[k];

			if (v->left > left[k] && sp_all++ < 4096) {
				sp_got[sp_n++] = (struct spawn){v->gl, v->gr, v->inc, v->rev};
			} else if (v->left && v->left + (uint32_t)gn() == left[k]) {
				uint32_t d = (uint32_t)((uint64_t)gn() * v->inc % nq);
				uint32_t want = v->rev ? (pos[k] + nq - d) % nq : (pos[k] + d) % nq;

				sp_dir_bad += v->pos != want;
			}
			if (v->left) {
				uint32_t back = (G.w + FX_GRAIN_LEN - (v->pos >> 16)) % FX_GRAIN_LEN;

				sp_head_bad += back < 50 || back > FX_GRAIN_LEN - 50;
			}
			left[k] = v->left;
			pos[k] = v->pos;
		}
	}
}

static void tex_setup(uint8_t tex, float size, float spread)
{
	fx_grain_init(&G, 1234u);
	grain_knobs(&G);
	G.tex = tex;
	G.size = size;
	G.spread = spread;
	sp_n = sp_all = sp_dir_bad = sp_head_bad = 0;
}

/* Every grain inside written audio and moving its way at both rates, through every knob's
 * extreme, a freeze hold, a freeze and a recapture; the spawn rate holds under jitter; pan
 * equal power within spread; texture 0 and spread 0: centered, exact steps; texture pitch
 * scatter and reversed grains at their rates; reversed grains click-free.
 */
/* The scan, as the granular mode drives it (the read center set a block at a time): at the
 * song's speed the grains are the input a fixed time late, an echo (one delay explains the
 * output); below it the read point falls behind and turns at the window's ends, and no single
 * delay explains more than a little of the output: a cloud, not a delayed copy. Bounded.
 */
#define SC_N 36000 /* 1.5 s at 24 kHz */
static float sc_in[SC_N + FX_GRAIN_LEN], sc_out[SC_N];

static double scan_corr(float scan)
{
	float l[N], r[N], lag = 2400.0f, max = (float)(FX_GRAIN_LEN - 2 * FX_GRAIN_BLK), peak = 0.0f;
	uint32_t rng = 77u;
	bool back = false;
	double best = 0.0, eo = 0.0;

	fx_hs = 1;
	fx_grain_init(&G, 11u);
	G.mix = 1.0f;
	G.size = 0.3f;
	G.pitch = G.tone = 0.5f;
	G.spread = G.fb = 0.0f;
	G.vs = 1.0f;
	for (int f = 0; f < SC_N + FX_GRAIN_LEN; f += gn()) {
		for (int i = 0; i < gn(); i++) {
			sc_in[f + i] = l[i] = r[i] = 9000.0f * ((float)(fx_rng(&rng) >> 8) * (1.0f / 8388608.0f) - 1.0f);
		}
		fx_grain_set(&G, 1.0f);
		lag += (back ? -1.0f : 1.0f) * (1.0f - scan) * FX_GRAIN_BLK;
		back = lag >= max ? true : lag <= 0.0f ? false : back;
		lag = lag > max ? max : lag < 0.0f ? 0.0f : lag;
		G.rate = 24000.0f / FX_FS; /* within the block the center rides with the write head */
		G.c = (float)G.w - lag;
		G.c += G.c < 0.0f ? (float)FX_GRAIN_LEN : 0.0f;
		fx_grain_write(&G, l, r, gn());
		fx_grain_run(&G, l, r, gn());
		for (int i = 0; i < gn() && f >= FX_GRAIN_LEN; i++) {
			sc_out[f - FX_GRAIN_LEN + i] = l[i];
			peak = fabsf(l[i]) > peak ? fabsf(l[i]) : peak;
		}
	}
	fx_hs = 0;
	CHECK(peak > 1000.0f && peak < 40000.0f);
	for (int t = 0; t < SC_N; t++) {
		eo += (double)sc_out[t] * sc_out[t];
	}
	for (int d = 0; d < FX_GRAIN_LEN; d += 1) {
		double c = 0.0, ei = 0.0;

		for (int t = 0; t < SC_N; t += 3) { /* (white noise: a third of the samples do) */
			float x = sc_in[FX_GRAIN_LEN + t - d];

			c += (double)sc_out[t] * x;
			ei += (double)x * x;
		}
		c = fabs(c) / sqrt(ei * eo / 3.0 + 1e-9);
		best = c > best ? c : best;
	}
	return best;
}

static void test_grain_scan(void)
{
	double echo = scan_corr(1.0f), slow = scan_corr(0.25f), still = scan_corr(0.0f);

	printf("  grain scan: the output against the input at its best single delay: 1x %.2f, 0.25x %.2f, 0x %.2f\n",
	       echo, slow, still);
	CHECK(echo > 0.6);
	CHECK(slow < 0.3 && still < 0.3);
}

static void test_grain_texture(void)
{
	/* safety */
	for (int c = 0; c < 12; c++) {
		fx_hs = (uint8_t)(c & 1);
		tex_setup(c < 4 ? 0 : 0xFF, (float)(c % 3) * 0.5f, c >= 8 ? 1.0f : 0.5f);
		G.pitch = c % 4 >= 2 ? 1.0f : 0.0f; /* +24 / -24 st */
		G.speed = (float)(c % 5) / 4.0f;
		G.fb = c >= 6 ? 0.9f : 0.3f;
		tex_run(1500, NULL, NULL);
		G.fb = 1.0f;
		tex_run(500, NULL, NULL);
		G.fb = 0.3f;
		G.frozen = true;
		tex_run(500, NULL, NULL);
		fx_grain_recap(&G);
		tex_run(1200, NULL, NULL);
		CHECK(sp_head_bad == 0 && sp_dir_bad == 0 && sp_all > 20);
	}
	fx_hs = 0;
	printf("  granular safety: 12 settings x live / hold / frozen / recapture, every grain clear of "
	       "the head and moving its way\n");

	/* the spawn rate: every size / 4, jittered by spread (+-50 %) */
	for (int j = 0; j < 2; j++) {
		tex_setup(0, 0.25f, j ? 1.0f : 0.0f);
		tex_run(5000, NULL, NULL);
		double want = 5000.0 * N / (double)(G.len / 4);

		CHECK(fabs(sp_all - want) < (j ? 0.04 : 0.01) * want);
	}
	/* pan: equal power, within +-spread; spread 0 and texture 0: centered, the exact step */
	for (int s = 0; s < 3; s++) {
		int out = 0, neg = 0, off = 0;

		tex_setup(0, 0.0f, 0.5f * (float)s);
		tex_run(1500, NULL, NULL);
		for (int i = 0; i < sp_n; i++) {
			float gl = sp_got[i].gl, gr = sp_got[i].gr;

			out += fabsf(gl * gl + gr * gr - 2.0f) > 2e-3f || gr > 1.41422f || gl > 1.41422f;
			neg += gr < gl;
			off += gl != 1.0f || gr != 1.0f || sp_got[i].inc != 32768u;
		}
		CHECK(sp_n > 1000 && out == 0);
		CHECK(s ? neg > sp_n / 3 && neg < 2 * sp_n / 3 : off == 0);
	}
	/* spread's pitch: none below 0.4; at the top within +-0.6 st plus octave-up grains */
	for (int s = 0; s < 2; s++) {
		int out = 0, up = 0;

		tex_setup(0, 0.0f, s ? 1.0f : 0.4f);
		tex_run(1500, NULL, NULL);
		for (int i = 0; i < sp_n; i++) {
			double o = log2((double)sp_got[i].inc / 32768.0);

			up += o > 0.5;
			out += s ? fabs(o - (o > 0.5 ? 1.0 : 0.0)) > 0.6 / 12 + 1e-4 : sp_got[i].inc != 32768u;
		}
		CHECK(sp_n > 1000 && out == 0 && (s ? up > sp_n / 3 && up < sp_n / 2 : up == 0));
	}
	/* texture pitch scatter, its octaves; reversed grains 1 in 4, 1 in 2, all */
	for (int lv = 1; lv <= 3; lv++) {
		int oct[3] = {0}, rv = 0;

		tex_setup((uint8_t)(3 << 4 | lv << 6), 0.0f, 0.0f);
		tex_run(1500, NULL, NULL);
		for (int i = 0; i < sp_n; i++) {
			int z = sp_got[i].inc == 16384u ? 0 : sp_got[i].inc == 32768u ? 1 : sp_got[i].inc == 65536u ? 2 : -1;

			oct[z < 0 ? 0 : z] += z >= 0;
			rv += sp_got[i].rev;
		}
		double want = lv == 3 ? 1.0 : 0.25 * lv;

		CHECK(oct[0] + oct[1] + oct[2] == sp_n && fabs((double)rv / sp_n - want) < 0.05);
		for (int z = 0; z < 3; z++) {
			CHECK(oct[z] > sp_n / 4 && oct[z] < sp_n * 42 / 100);
		}
	}
	/* click-free: frozen sine, forward cloud vs all reversed, the largest sample step */
	float stepm[2];

	for (int j = 0; j < 2; j++) {
		float prev = 0.0f;

		tex_setup(j ? 0xC0 : 0, 0.3f, 0.0f);
		tex_run(600, NULL, NULL);
		G.frozen = true;
		stepm[j] = 0.0f;
		for (int b = 0; b < 600; b++) {
			float l[N] = {0}, r[N] = {0};

			grain_blk(l, r);
			float m = step_max(l, &prev);

			stepm[j] = b > 10 && m > stepm[j] ? m : stepm[j];
		}
	}
	CHECK(stepm[1] <= stepm[0] * 1.25f + 50.0f);
	printf("  granular texture: spawns every size / 4, pan equal power, pitch scatter, octaves, "
	       "reversed; step %.0f reversed / %.0f forward\n", stepm[1], stepm[0]);
}

static void test_cycles(void)
{
	static const char *name[] = {"filter lp/hp", "filter scoop", "filter mids", "color",
				     "echo-verb", "auto-wah", "duck", "split blend", "split lr2",
				     "split lr4"};
	static float l[N], r[N], key[N], cbuf[2][FX_ALIGN + N];
	const int blocks = 20000;

	for (int e = 0; e < 10; e++) {
		(void)extreme(e < 7 ? e : 0, 2, 0.6f, 1e9f); /* set up, mid knobs */
		fx_split_init(&P);
		fx_split_set(&P, e - 7, 150.0f);
		P.d = P.d0 = 1;
		for (int i = 0; i < N; i++) {
			l[i] = r[i] = key[i] = 3000.0f * (float)((i * 37) % 17 - 8);
		}
		unsigned long long t0 = TICKS();

		for (int b = 0; b < blocks; b++) {
			switch (e) {
			case 0: case 1: case 2:
				fx_filter_set(&F, 0.3f, 1.0f);
				fx_filter_run(&F, l, r, N);
				break;
			case 3:
				fx_color_set(&C, 1.0f);
				fx_color_run(&C, l, r, N);
				break;
			case 4:
				fx_verb_set(&S, 1.0f);
				fx_verb_run(&S, l, r, N);
				break;
			case 5:
				fx_wah_set(&W, 0.3f, 1.0f);
				fx_wah_run(&W, l, r, N);
				break;
			case 6:
				fx_duck_set(&D, 1.0f);
				fx_duck_run(&D, key, 0.1f, 0.11f, l, r, N);
				break;
			default:
				fx_split_pre(&P, l, r, cbuf[0] + FX_ALIGN, cbuf[1] + FX_ALIGN, 0.5f, 0.5f, N);
				fx_split_post(&P, l, r, cbuf[0] + FX_ALIGN, cbuf[1] + FX_ALIGN, 0.5f, 0.5f, N);
				break;
			}
		}
		double per = (double)(TICKS() - t0) / ((double)blocks * N);

		/* the admission costs (M4 estimates) are the engine's one table, eng_cycles */
		printf("  cpu %-13s %6.1f %s per frame\n", name[e], per, TICK_UNIT);
	}
	for (fx_hs = 0; fx_hs < 2; fx_hs++) { /* the band bank runs at 24 kHz at either rate */
		fx_bank_init(&BK);
		BK.wet = BK.waves = BK.noise = 1.0f;
		unsigned long long t0 = TICKS();

		for (int b = 0; b < blocks; b++) {
			memcpy(BK.in, l, sizeof(BK.in));
			BK.ph += 0.001f;
			fx_bank_set(&BK, 1.0f);
			fx_bank_run(&BK, l, r, N >> fx_hs);
		}
		printf("  cpu %-13s %6.1f %s per frame\n", fx_hs ? "band bank 24k" : "band bank",
		       (double)(TICKS() - t0) / ((double)blocks * (N >> fx_hs)), TICK_UNIT);
	}
	fx_hs = 1; /* the echo-verb's line is 12 kHz at either rate: per engine frame at 24 kHz */
	{
		unsigned long long t0 = TICKS();

		for (int b = 0; b < blocks; b++) {
			fx_verb_set(&S, 1.0f);
			fx_verb_run(&S, l, r, N / 2);
		}
		printf("  cpu %-13s %6.1f %s per frame\n", "echo-verb 24k",
		       (double)(TICKS() - t0) / ((double)blocks * (N / 2)), TICK_UNIT);
	}
	fx_hs = 0;
	for (int e = 0; e < 2; e++) { /* whammy 1 / 2 intervals */
		fx_shift_init(&H);
		H.bend = st_knob(7);
		H.iv2 = e == 1 ? 0.5f : 0.0f;
		unsigned long long t0 = TICKS();

		for (int b = 0; b < blocks; b++) {
			fx_shift_set(&H, 1.0f);
			fx_shift_run(&H, l, r, N);
		}
		printf("  cpu %-13s %6.1f %s per frame\n", e ? "whammy 2nd" : "whammy",
		       (double)(TICKS() - t0) / ((double)blocks * N), TICK_UNIT);
	}
	/* granular: a dense cloud (500 ms grains, spread 0.7, feedback 0.9, tone 0.3), plain or
	 * every texture field at its top; at 48 and 24 kHz, per engine frame
	 */
	for (int e = 0; e < 4; e++) {
		static const char *gname[] = {"granular", "granular tex", "granular 24k", "gran 24k tex"};
		static float src[N];
		double live = 0.0;

		fx_hs = (uint8_t)(e >= 2);
		fx_grain_init(&G, 1u);
		grain_knobs(&G);
		G.size = 0.85f;
		G.spread = 0.7f;
		G.fb = 0.9f;
		G.tone = 0.3f;
		G.tex = e & 1 ? 0xFF : 0;
		for (int i = 0; i < N; i++) {
			src[i] = 3000.0f * (float)((i * 37) % 17 - 8);
		}
		for (int b = 0; b < 2000; b++) { /* the cloud up */
			memcpy(l, src, sizeof(l));
			memcpy(r, src, sizeof(r));
			grain_blk(l, r);
		}
		unsigned long long t0 = TICKS();

		for (int b = 0; b < blocks; b++) {
			memcpy(l, src, sizeof(l));
			memcpy(r, src, sizeof(r));
			grain_blk(l, r);
		}
		double per = (double)(TICKS() - t0) / ((double)blocks * gn());

		for (int b = 0; b < 1000; b++) {
			grain_blk(l, r);
			for (int k = 0; k < FX_GRAIN_N; k++) {
				live += G.g[k].left ? 1.0 / 1000 : 0.0;
			}
		}
		printf("  cpu %-13s %6.1f %s per frame, %.1f grains live\n", gname[e], per, TICK_UNIT, live);
	}
	fx_hs = 0;
}

/* The mu-law line (granular's window, the wash's line; fx.h): the SNR of a round trip of a
 * three-tone mix stored at half scale as the line does, at a few levels (dB below a full-scale
 * mix). int16 at half scale would give ~92 dB at 0 dB.
 */
static void test_mulaw(void)
{
	static const int db[] = {0, -10, -20, -30, -40};
	double snr[5];

	for (int k = 0; k < 5; k++) {
		double a = 32768.0 * 0.5 * pow(10.0, db[k] / 20.0) / 3.0, s = 0.0, n = 0.0;

		for (int i = 0; i < 24000; i++) {
			double t = i / 24000.0;
			float x = (float)(a * (sin(PI2 * 110.0 * t) + sin(PI2 * 440.0 * t + 1.0) +
					      sin(PI2 * 2500.0 * t + 2.0)));
			double y = fx_mu_dec[fx_mu_enc(x)];

			s += (double)x * x;
			n += (y - x) * (y - x);
		}
		snr[k] = 10.0 * log10(s / n);
	}
	CHECK(snr[0] > 35.0 && snr[1] > 35.0 && snr[2] > 35.0 && snr[3] > 30.0);
	printf("  mu-law line SNR: %.1f / %.1f / %.1f / %.1f / %.1f dB at 0 / -10 / -20 / -30 / -40 dB\n",
	       snr[0], snr[1], snr[2], snr[3], snr[4]);
}

/* Band bank: a click into it (the grains' tap), the bands alone out (wet 1). ms of output from
 * t0 ms on; returns its power at hz (a single-bin DFT), *all the total power.
 */

static double bank_ring(double hz, int t0, int ms, double *all)
{
	static float l[N], r[N];
	int nb = N >> fx_hs;
	double fs = 48000.0 / (double)(1 << fx_hs), re = 0.0, im = 0.0, tot = 0.0;
	long t = 0;

	memset(BK.y, 0, sizeof(BK.y));
	for (int b = 0; b < (t0 + ms) / 2; b++) {
		memset(l, 0, sizeof(l));
		memset(r, 0, sizeof(r));
		memset(BK.in, 0, sizeof(BK.in));
		BK.in[0] = BK.in[1] = b == 0 ? 20000.0f : 0.0f;
		fx_bank_set(&BK, 1.0f);
		fx_bank_run(&BK, l, r, nb);
		for (int i = 0; i < nb && b >= t0 / 2 && b > 0; i++, t++) {
			double v = 0.5 * ((double)l[i] + (double)r[i]), p = 2.0 * M_PI * hz * (double)t / fs;

			re += v * cos(p);
			im += v * sin(p);
			tot += v * v;
		}
	}
	if (all) {
		*all = tot;
	}
	return 2.0 * (re * re + im * im) / (double)(t ? t : 1);
}

/* The bank's tail's end (fx_bank_quiet): a click, then silence in. It is not quiet while a block
 * still holds a step of 16 bits, and once it is the bands are at rest.
 */
static void test_bank_quiet(void)
{
	static float l[N], r[N];

	for (fx_hs = 0; fx_hs < 2; fx_hs++) {
		int nb = N >> fx_hs, quiet_at = -1;
		float last = 0.0f;

		fx_bank_init(&BK);
		BK.wet = 1.0f;
		BK.decay = 0.8f;
		for (int b = 0; b < 20000 && quiet_at < 0; b++) {
			float pk = 0.0f;

			memset(l, 0, sizeof(l));
			memset(r, 0, sizeof(r));
			memset(BK.in, 0, sizeof(BK.in));
			BK.in[0] = BK.in[1] = b == 0 ? 20000.0f : 0.0f;
			fx_bank_set(&BK, 1.0f);
			fx_bank_run(&BK, l, r, nb);
			for (int i = 0; i < nb; i++) {
				pk = fabsf(l[i]) > pk ? fabsf(l[i]) : pk;
				pk = fabsf(r[i]) > pk ? fabsf(r[i]) : pk;
			}
			CHECK(b == 0 || pk < 1.0f || !fx_bank_quiet(&BK)); /* a block that can be heard: not quiet after it */
			if (b > 0 && fx_bank_quiet(&BK)) {
				quiet_at = b;
				last = pk;
			}
		}
		CHECK(quiet_at > 500 && last < 1.0f && BK.peak == 0.0f && BK.y[0][0] == 0.0f && BK.y[9][1] == 0.0f);
		printf("  band bank%s: a full-scale click's tail is over after %d ms (the last block's peak %.3f of a 16-bit step)\n",
		       fx_hs ? " 24k" : "", 2 * quiet_at, (double)last);
	}
	fx_hs = 0;
}

/* The bank shed (fx_bank_shed). The input: a tone on every band's note (no key: root, fourth,
 * fifth from A2); the bands' sum out. blocks of it: the rms, *step the largest step from one
 * sample to the next (the first one from *last, the sample before).
 */
static double shed_run(int blocks, float *last, float *step)
{
	static const int8_t st[FX_BANK_N] = {0, 5, 7, 12, 17, 19, 24, 29, 31, 36};
	static float l[N], r[N];
	static long t;
	int nb = N >> fx_hs;
	double fs = 48000.0 / (double)(1 << fx_hs), sq = 0.0;

	*step = 0.0f;
	for (int b = 0; b < blocks; b++) {
		for (int i = 0; i < nb; i++, t++) {
			double x = 0.0;

			for (int k = 0; k < FX_BANK_N; k++) {
				x += 300.0 * sin(PI2 * 110.0 * pow(2.0, st[k] / 12.0) * (double)t / fs + (double)k);
			}
			BK.in[i] = (float)x;
			l[i] = r[i] = 0.0f;
		}
		fx_bank_set(&BK, 1.0f);
		fx_bank_run(&BK, l, r, nb);
		for (int i = 0; i < nb; i++) {
			float v = l[i] + BK.in[i]; /* wet 1: the left sum */

			*step = fabsf(v - *last) > *step ? fabsf(v - *last) : *step;
			*last = v;
			sq += (double)v * v;
		}
	}
	return sqrt(sq / (double)(blocks * nb));
}

/* A bank at rest has nothing fading. Bands let go while they rang, the bank put to rest before
 * their fade was over (its bus empty: it is not run, the fade does not count down): when it runs
 * again only its driven bands run (the bands let go came back for a fade's length with nothing
 * in them, and were counted: 150 cycles a frame over the cap for 12 blocks).
 */
static void test_bank_rest_fade(void)
{
	float last = 0.0f, d;

	fx_hs = 1;
	fx_bank_init(&BK);
	BK.wet = 1.0f;
	BK.decay = 0.8f;
	(void)shed_run(1500, &last, &d);
	fx_bank_shed(&BK, true, 0);
	(void)shed_run(2, &last, &d);
	CHECK(BK.drv == 0 && BK.live >= 8); /* (at 12 kHz: the bands it has there) */
	fx_bank_rest(&BK);
	CHECK(BK.live == 0);
	(void)shed_run(1, &last, &d);
	CHECK(BK.live == 0);
	fx_bank_shed(&BK, false, FX_BANK_N); /* driven again: all of them */
	(void)shed_run(1, &last, &d);
	CHECK(BK.live == FX_BANK_N);
	fx_hs = 0;
}

static void test_bank_shed(void)
{
	for (fx_hs = 0; fx_hs < 2; fx_hs++) {
		float last = 0.0f, d0, d1, d2, d3;
		double full, half, back, five;
		int rest = 0;

		fx_bank_init(&BK);
		BK.wet = 1.0f;
		BK.decay = 0.8f;
		(void)shed_run(1500, &last, &d0); /* 3 s: the bands have rung up */
		full = shed_run(200, &last, &d0);
		/* to 12 kHz between two blocks: the same level at once and after, no step */
		fx_bank_shed(&BK, true, FX_BANK_N);
		half = shed_run(20, &last, &d1);
		CHECK(BK.half && BK.live == FX_BANK_N && fabs(20.0 * log10(half / full)) < 1.0 && d1 < 1.5f * d0);
		(void)shed_run(1500, &last, &d1);
		half = shed_run(200, &last, &d1);
		CHECK(fabs(20.0 * log10(half / full)) < 1.5 && d1 < 1.5f * d0);
		/* and back */
		fx_bank_shed(&BK, false, FX_BANK_N);
		back = shed_run(20, &last, &d2);
		CHECK(!BK.half && fabs(20.0 * log10(back / half)) < 1.0 && d2 < 1.5f * d0);
		(void)shed_run(1500, &last, &d2);
		back = shed_run(200, &last, &d2);
		CHECK(fabs(20.0 * log10(back / full)) < 0.5); /* (the tones beat: the window is not the same one) */
		/* 5 bands: the quietest let go; they fade out (no step larger than the sound's own, all 10
		 * still run), then rest
		 */
		fx_bank_shed(&BK, false, 5);
		five = shed_run(1, &last, &d3);
		CHECK(__builtin_popcount(BK.drv) == 5 && BK.live == FX_BANK_N && d3 <= d0 && five > 0.5 * full);
		for (rest = 1; rest < 10000 && BK.live > 5; rest++) {
			float d;

			(void)shed_run(1, &last, &d);
			d3 = d > d3 ? d : d3;
		}
		CHECK(d3 <= d0 && rest == FX_BANK_FADE);
		five = shed_run(200, &last, &d3);
		CHECK(BK.live == 5 && five < full && five > 0.3 * full);
		fx_bank_shed(&BK, false, 8);
		CHECK(__builtin_popcount(BK.drv) == 8);
		fx_bank_shed(&BK, false, FX_BANK_N);
		(void)shed_run(1500, &last, &d3);
		CHECK(BK.live == FX_BANK_N && fabs(20.0 * log10(shed_run(200, &last, &d3) / full)) < 0.5);
		printf("  band bank shed%s: 12 kHz %+.2f dB of 24 kHz (largest step %.0f / %.0f, back %.0f); 5 bands %+.1f dB, the 5 let go faded out and at rest after %d ms, the largest step in the fade %.0f\n",
		       fx_hs ? " 24k" : "", 20.0 * log10(half / full), (double)d1, (double)d0, (double)d2, 20.0 * log10(five / full), 2 * rest, (double)d3);
	}
	fx_hs = 0;
}

static void test_bank(void)
{
	static float l[N], r[N];
	double all, on, off;

	for (fx_hs = 0; fx_hs < 2; fx_hs++) {
		/* no key: root, fourth, fifth from A2. It rings on its notes, not between them */
		fx_bank_init(&BK);
		BK.wet = 1.0f;
		BK.decay = 0.8f;
		on = bank_ring(110.0, 20, 400, &all);
		off = bank_ring(123.47, 20, 400, NULL);
		CHECK(on > 30.0 * off && on > 0.02 * all);
		CHECK(bank_ring(220.0, 20, 400, NULL) > 30.0 * bank_ring(185.0, 20, 400, NULL));
		/* pitch: an octave up, in semitone steps (37 / 48 is +13) */
		BK.pitch = 0.75f;
		CHECK(bank_ring(220.0, 20, 400, NULL) > 30.0 * bank_ring(110.0, 20, 400, NULL));
		BK.pitch = 37.0f / 48.0f;
		CHECK(bank_ring(233.08, 20, 400, NULL) > 30.0 * bank_ring(220.0, 20, 400, NULL));
		BK.pitch = 0.5f;
		/* the song's tuning: + 50 cents moves the bands off A */
		BK.base = 50.0f;
		CHECK(bank_ring(113.22, 20, 400, NULL) > 5.0 * bank_ring(110.0, 20, 400, NULL));
		BK.base = 0.0f;
		/* decay: the ring 300 ms on, long against short */
		(void)bank_ring(110.0, 300, 100, &on);
		BK.decay = 0.3f;
		(void)bank_ring(110.0, 300, 100, &off);
		CHECK(on > 1.0 && off < 1e-6 * on);
		/* tone: the tilt, low bands against high ones */
		BK.decay = 0.8f;
		BK.tone = 0.0f;
		on = bank_ring(110.0, 20, 400, NULL);
		off = bank_ring(880.0, 20, 400, NULL);
		BK.tone = 1.0f;
		CHECK(on > 100.0 * bank_ring(110.0, 20, 400, NULL) && bank_ring(880.0, 20, 400, NULL) > 100.0 * off);
		BK.tone = 0.5f;
		/* a key: stacked thirds of its scale */
		fx_bank_key(&BK, 0, false, false);
		CHECK(BK.root == 48 && BK.st[0] == 0 && BK.st[1] == 4 && BK.st[2] == 7 && BK.st[3] == 11 &&
		      BK.st[4] == 14 && BK.st[9] == 31);
		fx_bank_key(&BK, 9, true, false);
		CHECK(BK.root == 45 && BK.st[1] == 3 && BK.st[2] == 7 && BK.st[3] == 10 && BK.st[9] == 31);
		CHECK(bank_ring(130.81, 20, 400, NULL) > 30.0 * bank_ring(138.59, 20, 400, NULL)); /* C3, not C#3 */
		/* waves: a band's level swings from nothing to full with the phase, each band at its own */
		BK.waves = 1.0f;
		float lo = 1e9f, hi = 0.0f, lo1 = 1e9f;
		float full = 0.0f;

		for (int i = 0; i < 100; i++) {
			BK.ph = (float)i * 0.01f;
			fx_bank_set(&BK, 1.0f);
			lo = BK.lv[0] < lo ? BK.lv[0] : lo;
			hi = BK.lv[0] > hi ? BK.lv[0] : hi;
			lo1 = i == 75 ? BK.lv[1] : lo1; /* band 1 where band 0 is at its bottom */
		}
		BK.waves = 0.0f;
		fx_bank_set(&BK, 1.0f);
		full = BK.lv[0];
		CHECK(lo < 0.01f * full && hi > 0.99f * full && lo1 > 0.2f * full);
		/* noise: the levels wander, each band its own, never above the plain level */
		BK.noise = 1.0f;
		BK.nrate = 1.0f;
		bool differ = false, moved = false, bound = true;
		float was = 0.0f;

		for (int i = 0; i < 500; i++) {
			fx_bank_set(&BK, 1.0f);
			differ |= BK.lv[0] != BK.lv[5];
			moved |= i > 100 && BK.lv[0] != was;
			bound &= BK.lv[0] >= 0.0f && BK.lv[0] <= full;
			was = BK.lv[0];
		}
		CHECK(differ && moved && bound);
		BK.noise = 0.0f;
		/* full scale on a band at the longest ring: finite, under the ceiling */
		BK.decay = 1.0f;
		bool ok = true;

		for (int b = 0; b < 1000; b++) {
			for (int i = 0; i < (N >> fx_hs); i++) {
				BK.in[i] = 32767.0f * (float)sin(2.0 * M_PI * 110.0 * (double)(b * (N >> fx_hs) + i) /
								  (48000.0 / (double)(1 << fx_hs)));
				l[i] = r[i] = BK.in[i];
			}
			fx_bank_set(&BK, 1.0f);
			fx_bank_run(&BK, l, r, N >> fx_hs);
			for (int i = 0; i < (N >> fx_hs); i++) {
				ok &= l[i] == l[i] && fabsf(l[i]) <= 24001.0f && fabsf(r[i]) <= 24001.0f;
			}
		}
		CHECK(ok);
		/* the input gone: the ring ends in exact zeros */
		BK.decay = 0.5f;
		for (int b = 0; b < 4000; b++) {
			memset(BK.in, 0, sizeof(BK.in));
			memset(l, 0, sizeof(l));
			memset(r, 0, sizeof(r));
			fx_bank_set(&BK, 1.0f);
			fx_bank_run(&BK, l, r, N >> fx_hs);
		}
		CHECK(BK.peak == 0.0f && l[0] == 0.0f && r[(N >> fx_hs) - 1] == 0.0f);
		/* wet 0: nothing of it */
		BK.wet = 0.0f;
		fx_bank_set(&BK, 1.0f);
		for (int i = 0; i < N; i++) {
			l[i] = r[i] = BK.in[i] = 1000.0f;
		}
		fx_bank_set(&BK, 1.0f);
		fx_bank_run(&BK, l, r, N >> fx_hs);
		CHECK(l[0] == 1000.0f && r[(N >> fx_hs) - 1] == 1000.0f);
	}
	fx_hs = 0;
}

int main(void)
{
	test_mulaw();
	test_lphp();
	test_scoop();
	test_mids();
	test_clicks();
	test_verb();
	test_bank();
	test_bank_quiet();
	test_bank_shed();
	test_bank_rest_fade();
	test_duck();
	test_pow();
	test_extremes();
	test_color_noise();
	test_split();
	test_shift();
	test_grain();
	test_grain_cloud();
	test_grain_keep();
	test_grain_texture();
	test_grain_scan();
	test_cycles();
	printf("test_fx: %d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}
