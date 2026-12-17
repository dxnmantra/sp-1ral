#include "ds64_bank.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

/* One oscillator with an independent Gaussian rise and fall. */
typedef struct {
    float hz, center_ms, rise_ms, fall_ms, cosine, sine;
} Partial;

typedef struct {
    unsigned voice, first, count, offset, frames;
} Patch;

#include "ds64_tone.inc"

enum { RATE = DS64_TONE_RATE, TILE = 128, SIGMA = 32, ENV = 5 * SIGMA };
static int16_t wave[WAVE_FRAMES];

/* Restart the oscillator phase every tile to bound drift. */
static void synthesize(const Patch *p, const float *env)
{
    static float mix[TILE];
    for (unsigned start = 0; start < p->frames; start += TILE) {
        unsigned end = start + TILE < p->frames ? start + TILE : p->frames;
        memset(mix, 0, sizeof(mix));
        for (unsigned j = p->first; j < p->first + p->count; ++j) {
            const Partial *m = &partials[j];
            float center = m->center_ms * (RATE / 1000);
            float rise = m->rise_ms * (RATE / 1000);
            float fall = m->fall_ms * (RATE / 1000);
            if (center - 5.f * rise >= end || center + 5.f * fall < start)
                continue;
            float phase = m->hz * (6.283185307f / RATE);
            float c = (float)cos(phase), s = (float)sin(phase);
            float u = (float)cos(phase * start), v = (float)sin(phase * start);
            float a = fmaf(m->cosine, u, m->sine * v);
            float b = fmaf(m->sine, u, -m->cosine * v);
            float up = SIGMA / rise, down = SIGMA / fall;
            for (unsigned i = start; i < end; ++i) {
                float z = i < center ? (center - i) * up : (i - center) * down;
                if (z < ENV) {
                    unsigned k = (unsigned)z;
                    float g = fmaf(z - k, env[k+1] - env[k], env[k]);
                    mix[i-start] = fmaf(a, g, mix[i-start]);
                }
                float next = fmaf(a, c, b * s);
                b = fmaf(b, c, -a * s);
                a = next;
            }
        }
        for (unsigned i = start; i < end; ++i) {
            float y = mix[i-start];
            if (y > 1.f) y = 1.f;
            if (y < -1.f) y = -1.f;
            wave[p->offset + i] = (int16_t)(y * 32767.f);
        }
    }
    /* The extra, zero-initialized frame makes the last interpolation valid. */
}

void ds64_write_tones(FILE *out)
{
    float env[ENV+1];
    for (unsigned i = 0; i <= ENV; ++i) {
        float z = (float)i / SIGMA;
        env[i] = expf(-.5f * z * z);
    }
    fputs("const Ds64TonePatch ds64_tone_patches[DS64_TONE_COUNT] = {\n", out);
    for (unsigned i = 0; i < DS64_TONE_COUNT; ++i) {
        const Patch *p = &patches[i];
        assert(p->voice < DS64_VOICE_COUNT && p->frames > 0 && p->frames < 65536);
        assert(p->offset + p->frames < WAVE_FRAMES);
        assert(p->first + p->count <= sizeof(partials) / sizeof(partials[0]));
        if (p->voice != DS64_TOM)
            synthesize(p, env);
        fprintf(out, "    {%u, %u, %u},\n", p->voice, p->offset, p->frames);
    }
    fputs("};\nconst int16_t ds64_tone_wave[] = {\n", out);
    for (unsigned i = 0; i < WAVE_FRAMES; ++i)
        fprintf(out, "%d,%s", wave[i], (i + 1) % 16 ? " " : "\n");
    fputs("\n};\n", out);
}
