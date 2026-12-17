#ifndef DS64_H
#define DS64_H

#include "ds64_voices.h"
#include "ds64_tone.h"
#include "ds64_noise.h"
#include "ds64_patterns.h"

typedef struct {
    Ds64Tone tone;
    Ds64Noise noise;
    float gain[DS64_VOICE_COUNT];
} Ds64;

void ds64_init(Ds64 *d, float rate, uint32_t seed);
void ds64_reset(Ds64 *d);
void ds64_balance(Ds64 *d, float balance);
void ds64_hit(Ds64 *d, uint32_t mask);
/* mid is mono. With a non-null side, L = mid + side and R = mid - side. */
void ds64_render(Ds64 *d, float *mid, float *side, size_t frames);
uint32_t ds64_intro(unsigned id, unsigned tick);
uint32_t ds64_fill(unsigned id, unsigned bar, unsigned tick);

#endif
