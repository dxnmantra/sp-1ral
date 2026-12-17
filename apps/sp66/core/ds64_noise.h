#ifndef DS64_NOISE_H
#define DS64_NOISE_H

#include "ds64_voices.h"
#include <stdbool.h>
#include <stddef.h>

enum { DS64_NOISE_COUNT = 8 };

typedef struct {
    uint32_t pos;
    float gain;
} Ds64NoiseVoice;

typedef struct {
    Ds64NoiseVoice voice[DS64_NOISE_COUNT];
    uint32_t step;
} Ds64Noise;

void ds64_noise_init(Ds64Noise *n, float rate, uint32_t seed);
void ds64_noise_reset(Ds64Noise *n);
void ds64_noise_hit(Ds64Noise *n, uint32_t mask, const float *gains);
void ds64_noise_render(Ds64Noise *n, float *l, float *r, size_t frames);

#endif
