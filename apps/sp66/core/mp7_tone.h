#ifndef MP7_TONE_H
#define MP7_TONE_H

#include "mp7_voices.h"

#include <stddef.h>

enum { MP7_RESONANCES = 4, MP7_TONE_PATCHES = MP7_QUIJADA + 5 };

typedef struct {
    float x, y;
    float c, s;
    unsigned left, duration;
} Mp7Mode;

typedef struct {
    unsigned left, wait, index;
    float gain, fraction;
    float fast, slow, bend;
} Mp7Pulse;

typedef struct {
    Mp7Mode modes[MP7_TONE_PATCHES][MP7_RESONANCES];
    Mp7Pulse jaw, scrape;
    float frames_per_ms, jaw_gap;
    uint32_t jaw_phase, jaw_step, ripple_phase, ripple_step;
    unsigned short_stroke;
} Mp7Tone;

void mp7_tone_init(Mp7Tone *tone, float rate, uint32_t seed);
void mp7_tone_reset(Mp7Tone *tone);
void mp7_tone_hit(Mp7Tone *tone, uint32_t mask, const float *gains);
void mp7_tone_render(Mp7Tone *tone, float *output, size_t frames);

#endif
