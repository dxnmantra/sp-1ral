#include "ds64_bank.h"

#include <string.h>

void ds64_noise_reset(Ds64Noise *n)
{
    memset(n->voice, 0, sizeof(n->voice));
}

void ds64_noise_init(Ds64Noise *n, float rate, uint32_t seed)
{
    (void)seed; /* The hardware restarts each hit in phase. */
    ds64_noise_reset(n);
    n->step = (uint32_t)(65536.f * (DS64_NOISE_RATE / rate) + .5f);
}

void ds64_noise_hit(Ds64Noise *n, uint32_t mask, const float *gains)
{
    const unsigned cymbals = DS64_BIT(DS64_HAT)|DS64_BIT(DS64_OPEN)|DS64_BIT(DS64_RIDE);
    for (unsigned i = 0; i < DS64_NOISE_COUNT; ++i) {
        const Ds64NoisePatch *p = ds64_noise_patches + i;
        unsigned v = p->voice;
        Ds64NoiseVoice *a = n->voice+i;
        if ((mask & cymbals) && (DS64_BIT(v) & cymbals)) a->gain = 0.f;
        if (!(mask & DS64_BIT(v))) continue;
        int quiet = (v == DS64_HAT && (mask & DS64_HAT_SOFT)) ||
                    (v == DS64_SNARE && (mask & DS64_SNARE_SOFT)) ||
                    (v == DS64_SHAKER && (mask & DS64_SHAKER_SOFT));
        a->pos = 0;
        a->gain = gains[v] * p->peak * (quiet ? p->quiet : 1.f);
        if (v == DS64_SNARE && (mask & DS64_KICK_ACCENT))
            a->gain *= .957f;
    }
}

void ds64_noise_render(Ds64Noise *n, float *l, float *r, size_t frames)
{
    for (unsigned i = 0; i < DS64_NOISE_COUNT; ++i) {
        Ds64NoiseVoice *v = n->voice+i;
        float gain = v->gain;
        if (!gain) continue;
        uint32_t pos = v->pos, end = ds64_noise_patches[i].frames << 16;
        unsigned bit = ds64_noise_patches[i].voice;
        bool right = bit == DS64_SHAKER || bit == DS64_BRUSH || bit == DS64_RIDE || bit == DS64_CLAP;
        float *output = right ? r : l;
        const int8_t *a = ds64_noise_wave + ds64_noise_patches[i].offset;
        for (size_t j = 0; j < frames && pos < end; ++j, pos += n->step)
            output[j] += gain * ds64_unpack[127 + a[pos >> 16]];
        v->pos = pos;
        if (pos >= end) v->gain = 0.f;
    }
}
