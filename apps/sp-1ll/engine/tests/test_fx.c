/*
 * Host test for the sp-1ll effect DSP (fx.c), each block alone: the filter modes' responses
 * (lp / hp corners, scoop depth and its notch, the mids band's level and width), the spring's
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

/* Spring: an impulse, the wet energy in 50 ms windows; T60 from the decay slope. */
static void test_spring(void)
{
	static struct fx_spring s;
	static float l[N], r[N];
	double win[80] = {0};
	float k[3] = {0.0f, 170.0f / 255.0f, 1.0f};
	float t60s[3] = {0.5f, 2.0f, 4.0f};
	uint32_t rng = 99u;

	for (int t = 0; t < 3; t++) {
		fx_spring_init(&s, 1u, 2u);
		s.decay = k[t];
		s.drip = 0.0f;
		s.wet_only = true;
		memset(win, 0, sizeof(win));
		for (int b = 0; b < 80 * 25; b++) {
			for (int i = 0; i < N; i++) { /* 20 ms of noise at -6 dBFS */
				l[i] = r[i] = b < 10 ? (float)(fx_rng(&rng) >> 8) * (1.0f / 512.0f) - 16384.0f
						     : 0.0f;
			}
			fx_spring_set(&s, 1.0f);
			fx_spring_run(&s, l, r, N);
			for (int i = 0; i < N; i++) {
				win[b / 25] += (double)l[i] * l[i] + (double)r[i] * r[i];
			}
		}
		/* the slope between windows 4 (0.2 s) and the one 40 dB down or the last */
		int w1 = 4;

		while (w1 < 79 && 10.0 * log10(win[4] / (win[w1 + 1] + 1e-9)) < 40.0) {
			w1++;
		}
		double slope = 10.0 * log10(win[4] / win[w1]) / ((w1 - 4) * 0.05);
		double t60 = 60.0 / slope;

		printf("  spring: decay knob %.2f -> T60 %.2f s (%.1f)\n", k[t], t60, t60s[t]);
		CHECK(fabs(t60 - t60s[t]) <= 0.3 * t60s[t]);
		CHECK(win[1] > 0.0 && win[2] > 0.0); /* a tail, not just the echo */
	}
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
static struct fx_spring S;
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
	fx_spring_init(&S, 1u, 2u);
	fx_wah_init(&W);
	fx_duck_init(&D);
	F.f1 = F.f2 = F.lfo_d = F.lfo_r = F.sw = knob;
	F.mix = 1.0f;
	F.mode = (uint8_t)(e % 3);
	F.dj = knob > 0.5f ? 1.0f : -1.0f;
	C.drive = C.wow = C.crush = knob;
	C.tone = 1.0f - knob;
	S.decay = S.disp = S.drip = S.tone = knob;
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
			if (b == blocks / 4) {
				fx_spring_crash(&S);
			}
			fx_spring_set(&S, 1.0f);
			fx_spring_run(&S, l, r, N);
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

static void test_extremes(void)
{
	static const char *name[] = {"filter lp/hp", "filter scoop", "filter mids", "color",
				     "spring", "auto-wah", "duck"};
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
	g->size = 0.5f;            /* 20 ms */
	g->spray = 0.2f;
	g->warp = 128.0f / 255.0f; /* Hann */
	g->stretch = 170.0f / 255.0f;
	g->dens = 1.0f;
}

/* A sine (hz) block b into l, r. */
static void sine_blk(float *l, float *r, double hz, int b)
{
	for (int i = 0; i < N; i++) {
		l[i] = (float)(8000.0 * sin(PI2 * hz * (b * N + i) / 48000.0));
		r[i] = -l[i];
	}
}

/* The largest sample step of a block (left), carried over blocks. */
static float step_max(const float *l, float *prev)
{
	float m = 0.0f;

	for (int i = 0; i < N; i++) {
		m = fabsf(l[i] - *prev) > m ? fabsf(l[i] - *prev) : m;
		*prev = l[i];
	}
	return m;
}

/* Live, freeze, recapture on a sine: the fill lands exactly one window length after it starts,
 * no step beyond the held cloud's own; a frozen window keeps its samples; frozen for 10 minutes:
 * the level holds, finite, no denormals; warp tables; mono; extremes.
 */
static void test_grain(void)
{
	float l[N], r[N], prev = 0.0f, held = 0.0f, moving = 0.0f;
	int b = 0, land = -1;

	fx_grain_init(&G, 99u);
	CHECK(G.tab[1][0] == 0.0f && fabsf(G.tab[1][32] - 1.0f) < 1e-4f && fabsf(G.tab[1][64]) < 1e-4f);
	CHECK(G.tab[0][1] > 0.9f && G.tab[0][64] == 0.0f && G.tab[2][63] > 0.9f && G.tab[2][0] == 0.0f);
	grain_knobs(&G);
	for (; b < 300; b++) { /* live */
		sine_blk(l, r, 220.0, b);
		fx_grain_set(&G, 1.0f);
		fx_grain_write(&G, l, r, N);
		fx_grain_run(&G, l, r, N);
	}
	G.frozen = true;
	static int16_t keep[FX_GRAIN_WIN];

	memcpy(keep, G.buf, sizeof(keep));
	for (; b < 600; b++) { /* frozen: the input is another tone, unheard */
		sine_blk(l, r, 330.0, b);
		fx_grain_set(&G, 1.0f);
		fx_grain_run(&G, l, r, N);
		float m = step_max(l, &prev);

		held = b > 350 && m > held ? m : held;
	}
	CHECK(memcmp(keep, G.buf, sizeof(keep)) == 0);
	fx_grain_recap(&G);
	int rb = b;
	uint32_t w0 = G.w;

	for (; b < 900; b++) { /* recapture from the 330 Hz tone */
		sine_blk(l, r, 330.0, b);
		fx_grain_set(&G, 1.0f);
		bool was = G.fill != 0;

		if (was) { /* the engine writes a frozen window no more */
			fx_grain_write(&G, l, r, N);
		}
		if (was && !G.fill) {
			land = b;
		}
		fx_grain_run(&G, l, r, N);
		float m = step_max(l, &prev);

		moving = m > moving ? m : moving;
	}
	CHECK(land == rb + 6144 / N - 1); /* 6,144 frames = 64 blocks from the recapture */
	CHECK(G.frozen && G.w == w0 && G.xg == 1.0f);
	/* the held level on the 330 Hz steps: the same tone frozen */
	float held2 = 0.0f;

	for (; b < 1200; b++) {
		fx_grain_set(&G, 1.0f);
		fx_grain_run(&G, l, r, N);
		float m = step_max(l, &prev);

		held2 = m > held2 ? m : held2;
	}
	float lim = (held > held2 ? held : held2) * 1.25f + 50.0f;

	CHECK(moving <= lim);
	printf("  granular: recapture lands after 6144 frames (block %d), step %.0f moving / %.0f held\n",
	       land, moving, lim);
	/* 10 minutes frozen: level of the first vs the last minute, finite, no denormals */
	double e0 = 0.0, e1 = 0.0;
	int bad = 0, per_min = 60 * 48000 / N;

	for (int k = 0; k < 10 * per_min; k++) {
		G.warp = (k / per_min) & 1 ? 0.2f : 128.0f / 255.0f; /* off Hann every other minute */
		G.warp = k < per_min || k >= 9 * per_min ? 128.0f / 255.0f : G.warp;
		fx_grain_set(&G, 1.0f);
		memset(l, 0, sizeof(l));
		memset(r, 0, sizeof(r));
		fx_grain_run(&G, l, r, N);
		bad += bad_val(l, 4 * 32768.0f) + bad_val(r, 4 * 32768.0f);
		for (int i = 0; i < N; i++) {
			e0 += k < per_min ? (double)l[i] * l[i] : 0.0;
			e1 += k >= 9 * per_min ? (double)l[i] * l[i] : 0.0;
		}
	}
	double drift = 10.0 * log10(e1 / e0);

	CHECK(bad == 0 && fabs(drift) < 0.5 && G.c >= 0.0f && G.c < (float)G.n);
	printf("  granular: 10 min frozen, level drift %+.3f dB, finite, no denormals\n", drift);
	/* mono: 256 ms, the sum */
	fx_grain_reset(&G, true);
	CHECK(G.n == 12288);
	sine_blk(l, r, 220.0, 0);
	l[0] = 1000.0f;
	r[0] = 3000.0f;
	fx_grain_write(&G, l, r, N);
	CHECK(G.buf[0] == 2000 && G.buf[12288] == 2000);
	/* extremes: every knob 0 / 1, square + noise in, live / frozen / recapturing */
	int ext = 0;

	for (int k = 0; k <= 4; k++) {
		uint32_t rng = 7u;

		fx_grain_reset(&G, k & 1);
		G.speed = G.pitch = G.size = G.spray = G.warp = G.stretch = G.dens = (float)k / 4.0f;
		G.vs = k == 4 ? 0.5f : 1.0f;
		for (int j = 0; j < 3000; j++) {
			for (int i = 0; i < N; i++) {
				float z = (float)(fx_rng(&rng) >> 8) * (1.0f / 8388608.0f) - 1.0f;

				l[i] = (((j * N + i) / 40) & 1 ? 32767.0f : -32768.0f) * 0.7f + 9000.0f * z;
				r[i] = -l[i];
			}
			if (j == 1000) {
				G.frozen = true;
			}
			if (j == 2000) {
				fx_grain_recap(&G);
			}
			fx_grain_set(&G, 1.0f);
			if (!G.frozen) {
				fx_grain_write(&G, l, r, N);
			}
			fx_grain_run(&G, l, r, N);
			bad += bad_val(l, 4 * 32768.0f) + bad_val(r, 4 * 32768.0f);
		}
		ext++;
	}
	CHECK(bad == 0);
	printf("  granular: %d extreme settings (live, frozen, recapturing), finite, bounded\n", ext);
}

static void test_cycles(void)
{
	static const char *name[] = {"filter lp/hp", "filter scoop", "filter mids", "color",
				     "spring", "auto-wah", "duck", "split blend", "split lr2",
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
				fx_spring_set(&S, 1.0f);
				fx_spring_run(&S, l, r, N);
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
	for (int e = 0; e < 4; e++) { /* whammy 1 / 2 intervals, granular stereo / mono */
		static const char *gname[] = {"whammy", "whammy 2nd", "granular", "granular mono"};

		fx_shift_init(&H);
		H.bend = st_knob(7);
		H.iv2 = e == 1 ? 0.5f : 0.0f;
		fx_grain_init(&G, 1u);
		fx_grain_reset(&G, e == 3);
		grain_knobs(&G);
		G.warp = 0.3f;
		unsigned long long t0 = TICKS();

		for (int b = 0; b < blocks; b++) {
			if (e < 2) {
				fx_shift_set(&H, 1.0f);
				fx_shift_run(&H, l, r, N);
			} else {
				fx_grain_set(&G, 1.0f);
				fx_grain_write(&G, l, r, N);
				fx_grain_run(&G, l, r, N);
			}
		}
		printf("  cpu %-13s %6.1f %s per frame\n", gname[e],
		       (double)(TICKS() - t0) / ((double)blocks * N), TICK_UNIT);
	}
}

int main(void)
{
	test_lphp();
	test_scoop();
	test_mids();
	test_clicks();
	test_spring();
	test_duck();
	test_pow();
	test_extremes();
	test_split();
	test_shift();
	test_grain();
	test_cycles();
	printf("test_fx: %d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}
