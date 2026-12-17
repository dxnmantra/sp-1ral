#ifndef DS64_TONE_H
#define DS64_TONE_H

#include "ds64_voices.h"
#include <stdbool.h>
#include <stddef.h>

enum { DS64_TONE_COUNT = 11 };

typedef struct {
    uint32_t pos;
    float gain;
} Ds64ToneVoice;

typedef struct {
    Ds64ToneVoice voice[DS64_TONE_COUNT];
    uint32_t step;
} Ds64Tone;

void ds64_tone_init(Ds64Tone *t, float rate, uint32_t seed);
void ds64_tone_reset(Ds64Tone *t);
void ds64_tone_hit(Ds64Tone *t, uint32_t mask, const float *gains);
void ds64_tone_render(Ds64Tone *t, float *l, float *r, size_t frames);

#endif
