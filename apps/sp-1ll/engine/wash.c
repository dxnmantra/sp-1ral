/* SPDX-License-Identifier: Apache-2.0 */
#include <string.h>
#include "wash.h"

void wash_lv_init(struct wash_lv *w, uint32_t idx)
{
	memset(w, 0, sizeof(*w));
	for (uint32_t j = 0; j < WASH_LAYERS; j++) {
		fx_grain_init(&w->g[j], 0x9E3779B9u * (idx * WASH_LAYERS + j + 1u));
	}
}

/* The scan's reach in the window (the most the read point falls behind) and its step a block. */
static float scan_reach(const uint8_t *rec)
{
	float max = (float)(FX_GRAIN_LEN - 2 * FX_GRAIN_BLK);

	return max - (1.0f - (float)rec[WASH_HEAD] * (1.0f / 255.0f)) * max;
}

static float scan_step(const uint8_t *rec)
{
	return (float)(255 - rec[WASH_SCAN]) * (FX_GRAIN_BLK * (1.0f / 255.0f));
}

/* One block of the scan, as the granular mode's: below the song's speed the read point falls
 * behind the playhead, turns at the window's oldest audio and comes back.
 */
static void scan_next(float *lag, bool *back, float d, float reach)
{
	*lag += *back ? -d : d;
	if (*lag >= reach) {
		*lag = reach;
		*back = true;
	} else if (*lag <= 0.0f) {
		*lag = 0.0f;
		*back = false;
	}
}

void wash_lv_at(struct wash_lv *w, const uint8_t *rec, uint32_t blocks)
{
	float d = scan_step(rec), reach = scan_reach(rec), lag = 0.0f;
	bool back = false;

	for (uint32_t b = 0; b < blocks; b++) {
		scan_next(&lag, &back, d, reach);
	}
	for (int j = 0; j < WASH_LAYERS; j++) {
		w->lag[j] = lag;
		w->back[j] = back;
	}
	w->blk = blocks;
}

void wash_lv_run(struct wash_lv *w, const uint8_t *rec, const float *il, const float *ir, float *ol,
		 float *orr, int nb, float mk)
{
	/* layers' powers add: 1 / sqrt(layers) */
	static const float norm[WASH_LAYERS + 1] = {1.0f, 1.0f, 0.70710678f, 0.57735027f, 0.5f};
	const float u = 1.0f / 255.0f;
	int nl = rec[WASH_NLAYER] < 1 ? 1 : rec[WASH_NLAYER] > WASH_LAYERS ? WASH_LAYERS : rec[WASH_NLAYER];
	float gain = norm[nl] * (rec[WASH_GAIN] ? (float)rec[WASH_GAIN] * (1.0f / 128.0f) : 1.0f);
	float max = (float)(FX_GRAIN_LEN - 2 * FX_GRAIN_BLK), base = (1.0f - (float)rec[WASH_HEAD] * u) * max;

	/* the level control: a loop that grows (feedback over a kept window) is held where its
	 * grains are 3 dB over the source: past that the feedback comes down with the excess. A
	 * level that stays under it is as it was
	 */
	float ctl = w->eout > 2.0f * w->ein && w->eout > 1.0f ? 2.0f * w->ein / w->eout : 1.0f, pin = 0.0f, pout = 0.0f;

	memset(ol, 0, sizeof(float) * (size_t)nb);
	memset(orr, 0, sizeof(float) * (size_t)nb);
	/* the drift: a new place to head for every 256 ms, approached over ~200 ms */
	if (!(w->blk & 127u)) {
		w->drt = (float)(int32_t)fx_rng(&w->g[0].rng) * (1.0f / 2147483648.0f);
	}
	w->dr += 0.01f * (w->drt - w->dr);
	for (int j = 0; j < nl; j++) {
		struct fx_grain *g = &w->g[j];
		float l[96] = {0}, r[96] = {0}, d = scan_step(rec);

		g->speed = 0.5f;
		g->pitch = (float)rec[WASH_PITCH] * u;
		g->size = (float)rec[WASH_SIZE] * u;
		g->spread = (float)rec[WASH_SPREAD] * u;
		g->fb = (float)rec[WASH_FB] * u * 0.96f; /* (never the freeze hold) */
		g->tone = (float)rec[WASH_TONE] * u;
		g->mix = 1.0f;
		g->vs = 1.0f;
		g->tex = rec[WASH_TEX];
		g->ov = (uint8_t)(1 + rec[WASH_DENS] * 7 / 255);
		g->keep = (float)rec[WASH_KEEP] * u;
		g->prev = (float)rec[WASH_REV] * u;
		g->poct = (float)rec[WASH_OCT] * u;
		fx_grain_set(g, 1.0f);
		/* the feedback's DC is taken out in the grains' own loop; what can still fill the
		 * window to its rail is feedback over a kept window with the grains in phase (no
		 * spread, 4 layers): the feedback stays under 4 x what the kept part and the grains
		 * in phase (norm x overlap / 2 of one) leave. 6 x is the most that kept 270 settings
		 * off the rail; the levels' defaults are all below it
		 */
		float co = g->norm * 0.5f * (float)g->ov, lim = 4.0f * (1.0f - g->kg) / (co > 1.0f ? co : 1.0f);

		g->fbg = g->fbg > lim ? lim : g->fbg;
		g->fbg *= ctl;
		scan_next(&w->lag[j], &w->back[j], d, scan_reach(rec));
		float c = (float)g->w - base - w->lag[j] - w->dr * (float)rec[WASH_DRIFT] * (0.25f * u) * max;
		float top = (float)g->w, low = (float)g->w - max;

		c = c > top ? top : c < low ? low : c;
		g->rate = 24000.0f / FX_FS;
		g->c = c < 0.0f ? c + (float)FX_GRAIN_LEN : c;
		if (!w->on) { /* the layers' grains staggered over one interval */
			g->next = (uint32_t)j * g->iv / (uint32_t)nl;
		}
		fx_grain_write(g, il, ir, nb);
		fx_grain_run(g, l, r, nb);
		for (int i = 0; i < nb; i++) {
			ol[i] += gain * l[i];
			orr[i] += gain * r[i];
		}
	}
	for (int i = 0; i < nb; i++) {
		pin += il[i] * il[i] + ir[i] * ir[i];
		pout += ol[i] * ol[i] + orr[i] * orr[i];
	}
	pin /= (float)nb;
	pout /= gain * gain * (float)nb;
	w->ein += (pin > w->ein ? 0.02f : 0.0002f) * (pin - w->ein);
	w->eout += 0.002f * (pout - w->eout);
	/* the make-up: one gain for the level's whole track, the studio's (wash.mjs: what the low
	 * cut and the grains' spread take, measured once over the song), so nothing here follows
	 * the music. A change is ramped over WASH_MK_MS; a level that starts, starts at its gain.
	 * The gain knob is on top of it.
	 */
	float mk0 = w->on ? w->mk : mk;

	w->mk = mk0 + (mk - mk0) * (2.0f / WASH_MK_MS);
	if ((w->mk > mk ? w->mk - mk : mk - w->mk) < 0.001f) {
		w->mk = mk;
	}
	for (int i = 0; i < nb; i++) {
		float g = mk0 + (w->mk - mk0) * (float)(i + 1) / (float)nb;

		ol[i] *= g;
		orr[i] *= g;
	}
	/* the level's sum: as it is up to half of full scale, over it bent toward full scale, which
	 * it nears and does not reach. The default levels pass half scale in a few samples of a
	 * hundred, so this curve is in their sound (a bake's level moves by 0.1-0.2 dB when the curve
	 * does); the level control above leaves them alone (ctl stays 1).
	 */
	for (int i = 0; i < nb; i++) {
		float v[2] = {ol[i] * (1.0f / 32768.0f), orr[i] * (1.0f / 32768.0f)};

		for (int c = 0; c < 2; c++) {
			float a = v[c] < 0.0f ? -v[c] : v[c], t = 2.0f * (a - 0.5f);

			a = a > 0.5f ? 0.5f + 0.5f * t / (1.0f + t) : a;
			v[c] = 32767.0f * (v[c] < 0.0f ? -a : a);
		}
		ol[i] = v[0];
		orr[i] = v[1];
	}
	w->on = true;
	w->blk++;
}
