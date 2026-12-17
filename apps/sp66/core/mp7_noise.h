#ifndef MP7_NOISE_H
#define MP7_NOISE_H

#include "mp7_voices.h"
#include <stddef.h>

enum {
    MP7_NOISE_COUNT = MP7_TAMBOURINE - MP7_SNARE + 1,
    MP7_GATE_POINTS = 13,
    MP7_CLICK_MODES = 3
};

typedef struct {
    float a1, a2, gain, inverse;
    unsigned frames;
} Mp7GatePoint;

typedef struct {
    float y, prev, a1, a2, gain;
    float d1, d2, dg, level;
    unsigned stage, left;
} Mp7Gate;

typedef struct {
    float c, s, x, y;
    unsigned duration, left;
} Mp7Click;

typedef struct {
    Mp7GatePoint curve[MP7_NOISE_COUNT][MP7_GATE_POINTS];
    Mp7Gate gates[MP7_NOISE_COUNT];
    Mp7Click click[MP7_CLICK_MODES];
    float dc, decay, previous, difference, older;
    uint32_t seed;
} Mp7Noise;

void mp7_noise_init(Mp7Noise *n, float rate, uint32_t seed);
void mp7_noise_reset(Mp7Noise *n);
void mp7_noise_hit(Mp7Noise *n, uint32_t mask, const float *gains);
void mp7_noise_render(Mp7Noise *n, float *output, size_t frames);

#endif
