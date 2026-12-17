#ifndef MP7_H
#define MP7_H

#include "mp7_noise.h"
#include "mp7_tone.h"
#include "mp7_voices.h"

enum { MP7_Q, MP7_G, MP7_T, MP7_EXTRAS };

typedef struct {
    Mp7Tone tone;
    Mp7Noise noise;
    float gain[MP7_VOICE_COUNT];
} Mp7;

extern const char *const mp7_voice_names[MP7_VOICE_COUNT];

void mp7_init(Mp7 *m, float rate, uint32_t seed);
void mp7_reset(Mp7 *m);
/* 0..1. The center of Balance and full Q/G/T reproduce the reference mix. */
void mp7_levels(Mp7 *m, float balance, const float extra[MP7_EXTRAS]);
void mp7_hit(Mp7 *m, uint32_t voices);
void mp7_render(Mp7 *m, float *output, size_t frames);

#endif
