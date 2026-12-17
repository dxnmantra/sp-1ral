#include "ds64_bank.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct { float hz, sine, cosine; } Mode;
typedef struct { uint16_t at; float amp; } Knot;
typedef struct {
    const Mode *modes;
    const Knot *env;
    const float *fir;
    unsigned mode_count, knot_count;
} Group;

enum { TAPS = 25, TILE = 128 };

typedef struct {
    unsigned bit, offset, frames, seed;
    const Group *groups;
    unsigned group_count;
    float peak, quiet;
} Patch;

/* Two groups color the same noise with different spectra and envelopes. */
#include "ds64_noise.inc"

typedef struct { float w, a, b; } Osc;
static int8_t wave[DS64_FRAMES];

static void synthesize(const Patch *p)
{
    static Osc osc[DS64_MAX_MODES];
    static float band[TILE], mix[TILE], random[TILE+TAPS-1];
    unsigned m = 0;
    uint32_t seed = p->seed;
    memset(random, 0, sizeof(random));
    for (unsigned g = 0; g < p->group_count; ++g) {
        const Group *group = p->groups + g;
        assert(m + group->mode_count <= DS64_MAX_MODES);
        for (unsigned j = 0; j < group->mode_count; ++j) {
            Mode a = group->modes[j];
            float w = a.hz * (6.28318531f / DS64_NOISE_RATE), c = (float)cos(w);
            osc[m++] = (Osc){ 2.f*c, a.cosine, fmaf(a.cosine, c, -a.sine * (float)sin(w)) };
        }
    }
    for (unsigned start = 0; start < p->frames; start += TILE) {
        m = 0;
        memset(mix, 0, sizeof(mix));
        for (unsigned i = 0; i < TILE; ++i) {
            seed = 1664525u * seed + 1013904223u;
            random[i + TAPS - 1] = (float)(seed >> 8) * (1.f / 8388608.f) - 1.f;
        }
        for (unsigned g = 0; g < p->group_count; ++g) {
            const Group *group = p->groups + g;
            const Knot *k = group->env;
            if (start >= k[group->knot_count-1].at) {
                m += group->mode_count;
                continue;
            }
            memset(band, 0, sizeof(band));
            for (unsigned j = 0; j < group->mode_count; ++j, ++m) {
                float w = osc[m].w, a = osc[m].a, b = osc[m].b;
                for (unsigned t = 0; t < TILE; t += 2) {
                    band[t] += a;
                    b = fmaf(w, a, -b);
                    band[t+1] += b;
                    a = fmaf(w, b, -a);
                }
                osc[m].a = a;
                osc[m].b = b;
            }
            if (group->fir) {
                /* Symmetric FIR. */
                for (unsigned i = 0; i < TILE; ++i) {
                    float y = group->fir[TAPS/2] * random[i+TAPS/2];
                    for (unsigned j = 0; j < TAPS/2; ++j)
                        y = fmaf(group->fir[j], random[i+j] + random[i+TAPS-1-j], y);
                    band[i] = y;
                }
            }
            for (unsigned j = 1; j < group->knot_count; ++j) {
                unsigned lo = k[j-1].at > start ? k[j-1].at : start;
                unsigned hi = k[j].at < start+TILE ? k[j].at : start+TILE;
                if (lo >= hi) continue;
                float d = (k[j].amp-k[j-1].amp) / (k[j].at-k[j-1].at);
                float a = fmaf(d, lo-k[j-1].at, k[j-1].amp);
                for (unsigned i = lo-start; i < hi-start; ++i) {
                    mix[i] = fmaf(a, band[i], mix[i]);
                    a += d;
                }
            }
        }
        memcpy(random, random + TILE, (TAPS - 1) * sizeof(float));
        /* Square-root companding preserves quiet tails in one byte/frame. */
        for (unsigned i = 0; i < TILE && start+i < p->frames; ++i) {
            int q = (int)fmaf(127.f, sqrtf(fabsf(mix[i])/p->peak), .5f);
            if (q > 127) q = 127;
            wave[p->offset+start+i] = mix[i] >= 0.f ? q : -q;
        }
    }
}

void ds64_write_noise(FILE *out)
{
    fputs("const Ds64NoisePatch ds64_noise_patches[DS64_NOISE_COUNT] = {\n", out);
    for (unsigned i = 0; i < DS64_NOISE_COUNT; ++i) {
        const Patch *p = &patches[i];
        assert(p->bit < DS64_VOICE_COUNT && p->frames > 0 && p->frames < 65536);
        assert(p->offset + p->frames <= DS64_FRAMES && p->peak > 0.f);
        synthesize(p);
        fprintf(out, "    {%u, %u, %u, %af, %af},\n",
                p->bit, p->offset, p->frames, (double)p->peak, (double)p->quiet);
    }
    fputs("};\nconst int8_t ds64_noise_wave[] = {\n", out);
    for (unsigned i = 0; i < DS64_FRAMES; ++i)
        fprintf(out, "%d,%s", wave[i], (i + 1) % 16 ? " " : "\n");
    fputs("\n};\nconst float ds64_unpack[255] = {\n", out);
    for (int i = -127; i <= 127; ++i) {
        float value = i*fabsf((float)i) / (127.f*127.f);
        fprintf(out, "    %af,\n", (double)value);
    }
    fputs("};\n", out);
}
