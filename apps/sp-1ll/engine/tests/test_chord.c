/*
 * Host tests for the chord module (chord.c): theory, voicing, arpeggio patterns, pitch of the
 * sounds (pad, pluck, the stem shifter) and the re-voice dip.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "chord.h"

#define BLK 96

static int checks, fails;

static void expect(int ok, const char *what)
{
	checks++;
	if (!ok) {
		fails++;
		printf("FAIL: %s\n", what);
	}
}

static union ch_buf buf;
static struct chord ch;

/* The autocorrelation peak of y[0..n) in lags [lo, hi] (parabolic interpolation). */
static double peak(const float *y, int n, int lo, int hi)
{
	double best = -1e300, c[3];
	int bl = lo, w = n - hi - 2;

	for (int l = lo; l <= hi; l++) {
		double acc = 0;

		for (int i = 0; i < w; i++) {
			acc += (double)y[i] * y[i + l];
		}
		if (acc > best) {
			best = acc;
			bl = l;
		}
	}
	for (int d = -1; d <= 1; d++) {
		c[d + 1] = 0;
		for (int i = 0; i < w; i++) {
			c[d + 1] += (double)y[i] * y[i + bl + d];
		}
	}
	double den = c[0] - 2 * c[1] + c[2];

	return bl + (den != 0 ? 0.5 * (c[0] - c[2]) / den : 0);
}

/* Frequency near ref (within a quarter tone or so): one period first, then the peak many
 * periods on, so a cent is a fraction of a sample.
 */
static double freq(const float *y, int n, double ref)
{
	double p0 = 48000.0 / ref, p1 = peak(y, n, (int)(p0 * 0.85), (int)(p0 * 1.15) + 1);
	int m = (int)(n / 3 / p1);

	m = m < 1 ? 1 : m;
	return 48000.0 * m / peak(y, n, (int)(m * p1 - p1 / 2), (int)(m * p1 + p1 / 2) + 1);
}

static double cents(double f, double ref)
{
	return 1200.0 * log2(f / ref);
}

/* Render nb blocks from t0 into y (src: a sine of fs Hz, 0 = silence). */
static uint64_t render(float *y, int nb, uint64_t t0, double fs)
{
	float src[BLK];

	for (int b = 0; b < nb; b++, t0 += BLK) {
		for (int i = 0; i < BLK; i++) {
			src[i] = fs > 0 ? (float)(8000.0 * sin(2 * M_PI * fs * (double)(t0 + (uint64_t)i) / 48000.0)) : 0.0f;
		}
		ch_render(&ch, &buf, src, y + b * BLK, t0);
	}
	return t0;
}

static void test_theory(void)
{
	struct ch_q q = {.key = 0, .deg = 1};
	int8_t iv[4], hv[3], r;
	uint8_t vo[4], v2[4];

	ch_tones(&q, iv, hv, &r);
	expect(iv[0] == 0 && iv[1] == 4 && iv[2] == 7 && iv[3] == 12 && r == 0, "C major I = C E G C");
	q.deg = 2;
	ch_tones(&q, iv, hv, &r);
	expect(iv[0] == 2 && iv[1] == 5 && iv[2] == 9 && r == 2, "ii = D F A");
	q.vdn = true; /* flip */
	ch_tones(&q, iv, hv, &r);
	expect(iv[1] == 6 && iv[2] == 9, "ii flipped = D F# A");
	q = (struct ch_q){.key = 0, .deg = 5, .zone = 1};
	ch_tones(&q, iv, hv, &r);
	expect(iv[0] == 7 && iv[1] == 11 && iv[2] == 14 && iv[3] == 17, "V7 = G B D F");
	expect(hv[0] == 7 && hv[1] == 11 && hv[2] == 17, "V7 harmonizer = root 3rd 7th");
	q.zone = 2;
	ch_tones(&q, iv, hv, &r);
	expect(iv[0] == 7 && iv[1] == 11 && iv[2] == 17 && iv[3] == 21, "V9 drops the 5th");
	expect(hv[0] == 11 && hv[1] == 17 && hv[2] == 21, "V9 harmonizer = 3rd 7th 9th");
	q = (struct ch_q){.key = 0x80 | 9, .deg = 1};
	ch_tones(&q, iv, hv, &r);
	expect(iv[1] == 3 && iv[2] == 7, "A minor i = minor triad");
	q = (struct ch_q){.key = 0, .deg = 1, .vup = true, .pup = 0};
	ch_tones(&q, iv, hv, &r);
	expect(iv[1] == 5, "vol+ sus4");
	q.pup = 4;
	ch_tones(&q, iv, hv, &r);
	expect(iv[1] == 7 && iv[2] == 12, "vol+ power");

	q = (struct ch_q){.key = 0, .deg = 1};
	ch_tones(&q, iv, hv, &r);
	ch_voice(iv, 0, 60, NULL, vo);
	int sum = vo[0] + vo[1] + vo[2] + vo[3];

	expect(vo[0] < vo[1] && vo[1] < vo[2] && vo[2] < vo[3], "voicing ascends");
	expect(sum >= 4 * 53 && sum <= 4 * 67, "voicing around the center");
	q.deg = 4; /* F after C: voice leading keeps the hand still */
	ch_tones(&q, iv, hv, &r);
	ch_voice(iv, 0, 60, vo, v2);
	int mv = 0;

	for (int k = 0; k < 4; k++) {
		mv += abs(v2[k] - vo[k]);
	}
	expect(mv <= 6, "I -> IV moves at most 6 semitones in all");
	for (int k = 0; k < 4; k++) {
		int pc = v2[k] % 12;

		expect(pc == 5 || pc == 9 || pc == 0, "IV voiced on F A C");
	}

	expect(ch_shift(0, 0, 0.0f, false) == -12.0f, "a copy on the note goes an octave down");
	expect(ch_shift(7, 0, 0.0f, false) == -5.0f, "a 5th above wraps to a 4th below");
	expect(ch_shift(4, 0, 2.0f, false) == 2.0f, "3rd over the 2nd: +2");
	expect(ch_shift(11, 7, 0.0f, true) == -1.0f, "parallel: V root (-5) + 3rd (+4)");
}

static void test_arp(void)
{
	uint32_t a = 7, b = 7;
	int up[8], dn[8], ud[8], ok = 1, same = 1;

	for (int k = 0; k < 8; k++) {
		up[k] = ch_arp_idx(CH_UP, 1, (uint32_t)k, 4, &a);
		dn[k] = ch_arp_idx(CH_UP, -1, (uint32_t)k, 4, &a);
		ud[k] = ch_arp_idx(CH_UPDOWN, 1, (uint32_t)k, 4, &a);
	}
	for (int k = 0; k < 8; k++) {
		ok &= up[k] == k % 4 && dn[k] == 3 - k % 4;
	}
	expect(ok, "up / reversed");
	expect(ud[0] == 0 && ud[3] == 3 && ud[4] == 2 && ud[6] == 0 && ud[7] == 1, "up-down 0123210");
	expect(ch_arp_idx(CH_UPDOWN, -1, 0, 4, &a) == 3, "up-down reversed starts at the top");
	a = b = 12345;
	for (int k = 0; k < 64; k++) {
		int x = ch_arp_idx(CH_RANDOM, 1, (uint32_t)k, 8, &a);

		same &= x == ch_arp_idx(CH_RANDOM, -1, (uint32_t)k, 8, &b) && x >= 0 && x < 8;
	}
	expect(same, "random: the same from the same seed, either direction");
}

static float y[48000 * 2];

static void test_pitch(void)
{
	static const uint8_t prm[15] = {0};
	char msg[96];

	for (int type = CH_PAD; type <= CH_PLUCK; type++) {
		for (int note = 45; note <= 81; note += 12) {
			for (int b = -1; b <= 1; b++) { /* the play ratio: -/+ 100 cents, and a bend */
				ch_init(&ch, 1);
				ch_load(&ch, &buf, type, prm);
				ch.base = 100.0f * (float)b;
				ch.bend = b ? -0.5f * (float)b : 0.0f;
				ch_post(&ch, 0, CH_EV_ON, 0, (float)note, 0);
				render(y, 500, 0, 0);
				double ref = 440.0 * pow(2.0, (note - 69 + 1.0 * b - 0.5 * b) / 12.0);
				double c = cents(freq(y + 4800, 24000, ref), ref);

				snprintf(msg, sizeof(msg), "%s note %d ratio %+d: %.2f cents", type ? "pluck" : "pad",
					 note, b, c);
				expect(fabs(c) < 10.0, msg);
			}
		}
	}
	printf("  pad / pluck in tune (< 10 cents) from A2 to A5, with play ratio and bend\n");
}

/* The stem shifter: a sine in, one copy shifted from note n to the chord tone. 200 Hz: its
 * period divides the 30 ms window, so the taps' crossfades add no beating (as test_fx). */
static void test_shift(void)
{
	static const uint8_t prm[15] = {0};
	double worst = 0;
	char msg[96];

	for (int tone = 0; tone < 12; tone++) {
		ch_init(&ch, 1);
		ch_load(&ch, &buf, CH_HARM, prm);
		ch.nrel = 0.0f;
		ch.par = false;
		ch_post(&ch, 0, CH_EV_ON, 0, (float)tone, 0);
		render(y, 500, 0, 200.0);
		double s = ch_shift(tone, 0, 0.0f, false);
		double c = cents(freq(y + 9600, 28800, 200.0 * pow(2.0, s / 12.0)), 200.0 * pow(2.0, s / 12.0));

		snprintf(msg, sizeof(msg), "harmonizer copy %+.0f st: %.2f cents", s, c);
		expect(fabs(c) < 5.0, msg);
		worst = fabs(c) > worst ? fabs(c) : worst;
	}
	/* the bend: total clamped to +/- 24 */
	ch_init(&ch, 1);
	ch_load(&ch, &buf, CH_HARM, prm);
	ch.par = false;
	ch.nrel = 0.0f;
	ch.bend = 2.0f;
	ch_post(&ch, 0, CH_EV_ON, 0, 4.0f, 0);
	render(y, 500, 0, 200.0);
	expect(fabs(cents(freq(y + 9600, 28800, 200.0 * pow(2.0, 6.0 / 12.0)), 200.0 * pow(2.0, 6.0 / 12.0))) < 5.0,
	       "harmonizer copy +4 st bent +2");
	printf("  harmonizer copies within 5 cents (worst %.2f)\n", worst);
}

/* A re-voice: the changed tone dips 5 ms and retunes: no step in the output larger than the
 * chord's own largest sample step before or after (a click would be).
 */
static void test_revoice(void)
{
	static const uint8_t prm[15] = {0};

	for (int type = CH_PAD; type <= CH_HARM; type += CH_HARM - CH_PAD) {
		float steady = 0, worst = 0;

		ch_init(&ch, 1);
		ch_load(&ch, &buf, type, prm);
		ch.par = true;
		for (int k = 0; k < 3; k++) {
			ch_post(&ch, 0, CH_EV_ON, k, (float)(type == CH_PAD ? 60 + 4 * k : 4 * k), 0);
		}
		uint64_t t = render(y, 200, 0, 200.0);

		for (int i = 100 * BLK; i < 200 * BLK; i++) {
			steady = fmaxf(steady, fabsf(y[i] - y[i - 1]));
		}
		ch_post(&ch, t + 30, CH_EV_DIP, 1, 240.0f, 0);
		ch_post(&ch, t + 270, CH_EV_TUNE, 1, (float)(type == CH_PAD ? 63 : 3), 0);
		y[0] = y[200 * BLK - 1];
		render(y + 1, 200, t, 200.0);
		for (int i = 1; i <= 10 * BLK; i++) {
			worst = fmaxf(worst, fabsf(y[i] - y[i - 1]));
		}
		for (int i = 100 * BLK; i <= 200 * BLK; i++) {
			steady = fmaxf(steady, fabsf(y[i] - y[i - 1]));
		}
		printf("  %s re-voice: largest step %.1f, the chords' own %.1f\n",
		       type == CH_PAD ? "pad" : "harmonizer", (double)worst, (double)steady);
		expect(worst <= steady, type == CH_PAD ? "pad re-voice: no click"
						       : "harmonizer re-voice: no click");
	}
}

/* Envelope: an OFF releases, the tone goes silent; events land on their frame. */
static void test_events(void)
{
	static const uint8_t prm[15] = {0};

	ch_init(&ch, 1);
	ch_load(&ch, &buf, CH_PLUCK, prm);
	ch_post(&ch, 1000, CH_EV_ON, 0, 60.0f, 0);
	render(y, 20, 0, 0);
	int first = -1;

	for (int i = 0; i < 20 * BLK && first < 0; i++) {
		first = y[i] != 0.0f ? i : -1;
	}
	expect(first == 1000, "an ON sounds from its frame");
	ch_post(&ch, 20 * BLK, CH_EV_OFF, 0, 0.0f, 0);
	render(y, 1000, 20 * BLK, 0);
	expect(ch_silent(&ch), "released: silent");
}

int main(void)
{
	test_theory();
	test_arp();
	test_pitch();
	test_shift();
	test_revoice();
	test_events();
	printf("test_chord: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}
