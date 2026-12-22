/* SPDX-License-Identifier: Apache-2.0 */
#include <string.h>
#include "wash.h"

void wash_lv_init(struct wash_lv *w, uint32_t idx)
{
	memset(w, 0, sizeof(*w));
	w->mk = 1.0f;
	for (uint32_t j = 0; j < WASH_LAYERS; j++) {
		fx_grain_init(&w->g[j], 0x9E3779B9u * (idx * WASH_LAYERS + j + 1u));
	}
}

void wash_lv_run(struct wash_lv *w, const uint8_t *rec, const float *il, const float *ir, float *ol,
		 float *orr, int nb, float pd)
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
		float l[96] = {0}, r[96] = {0}, d = (float)(255 - rec[WASH_SCAN]) * (FX_GRAIN_BLK * u);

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
		/* the scan, as the granular mode's: below the song's speed the read point falls
		 * behind the playhead, turns at the window's oldest audio and comes back
		 */
		w->lag[j] += w->back[j] ? -d : d;
		if (w->lag[j] >= max - base) {
			w->lag[j] = max - base;
			w->back[j] = true;
		} else if (w->lag[j] <= 0.0f) {
			w->lag[j] = 0.0f;
			w->back[j] = false;
		}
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
	/* the make-up: the level as loud as the dry share it stands for (pd: its power this block,
	 * before the low cut), both powers over the same WASH_MK_S seconds of the source sounding
	 * (from its start: over what there has been, and nothing moves in its first second), so
	 * what the low cut and the grains' spread take is given back, 12 dB at most, and a level
	 * louder than its source is left so. Held while the source is silent (the grains ring out
	 * as they are). The gain knob is on top of it.
	 */
	float mk0 = w->mk;

	if (pd > 1.0f) {
		float kk = 1.0f / (float)++w->act;

		kk = kk < 0.002f / WASH_MK_S ? 0.002f / WASH_MK_S : kk;
		w->ed += kk * (pd - w->ed);
		w->ew += kk * (pout * norm[nl] * norm[nl] - w->ew);
		if (w->act > 500u) {
			float q = w->ew > 1.0f ? w->ed / w->ew : 1.0f, g = 1.0f;

			q = q < 1.0f ? 1.0f : q > 16.0f ? 16.0f : q;
			for (int it = 0; it < 6; it++) { /* sqrt(q), q in 1 .. 16 */
				g = 0.5f * (g + q / g);
			}
			w->mk += 0.02f * (g - w->mk);
		}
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
