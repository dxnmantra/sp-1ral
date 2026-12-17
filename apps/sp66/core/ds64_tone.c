#include "ds64_bank.h"

#include <string.h>

void ds64_tone_reset(Ds64Tone *t)
{
    memset(t->voice, 0, sizeof(t->voice));
}

void ds64_tone_init(Ds64Tone *t, float rate, uint32_t seed)
{
    (void)seed;
    ds64_tone_reset(t);
    t->step = (uint32_t)(65536.f * (DS64_TONE_RATE / rate) + .5f);
}

void ds64_tone_hit(Ds64Tone *t, uint32_t mask, const float *gains)
{
    /* A pitch change restarts the tom. Don't leave the low tail ringing
     * under a high stroke during the Funk, Samba and Disco fills. */
    const unsigned toms = DS64_BIT(DS64_TOM) | DS64_BIT(DS64_LOW);
    for (unsigned i = 0; i < DS64_TONE_COUNT; ++i) {
        unsigned v = ds64_tone_patches[i].voice;
        if ((mask & toms) && (DS64_BIT(v) & toms))
            t->voice[i].gain = 0.f;
        if (!(mask & DS64_BIT(v))) continue;
        float gain = gains[v];
        /* On the accented Disco backbeat the kick and snare both dip,
         * while the low tom in variation 4 is stronger. */
        if (v == DS64_KICK && (mask & DS64_KICK_ACCENT))
            gain *= (mask & DS64_BIT(DS64_SNARE)) ? 1.36f : 1.41f;
        if (v == DS64_LOW && (mask & DS64_KICK_ACCENT))
            gain *= 1.20f;
        t->voice[i].pos = 0;
        t->voice[i].gain = gain / 32767.f;
    }
}

void ds64_tone_render(Ds64Tone *t, float *l, float *r, size_t frames)
{
    for (unsigned i = 0; i < DS64_TONE_COUNT; ++i) {
        Ds64ToneVoice *v = &t->voice[i];
        if (!v->gain) continue;
        const Ds64TonePatch *p = &ds64_tone_patches[i];
        const int16_t *w = ds64_tone_wave + p->offset;
        uint32_t pos = v->pos, end = p->frames << 16;
        /* The fill tom uses the same low drum one octave higher. */
        uint32_t step = p->voice == DS64_TOM ? 2 * t->step : t->step;
        unsigned bit = p->voice;
        bool right = bit == DS64_MID || bit == DS64_BELL || bit == DS64_LOW_BELL ||
                     bit == DS64_RIM || bit == DS64_CLAVE;
        float *output = right ? r : l;
        for (size_t j = 0; j < frames && pos < end; ++j, pos += step) {
            unsigned k = pos >> 16;
            float frac = (pos & 65535u) * (1.f / 65536.f);
            float value = v->gain * (w[k] + frac * (w[k+1] - w[k]));
            if (bit == DS64_KICK) {
                l[j] += value * (.93f / 1.93f);
                r[j] += value * (1.f / 1.93f);
            } else {
                output[j] += value;
            }
        }
        v->pos = pos;
        if (pos >= end) v->gain = 0.f;
    }
}
