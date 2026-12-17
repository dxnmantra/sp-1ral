#ifndef DS64_BANK_H
#define DS64_BANK_H

#include "ds64_tone.h"
#include "ds64_noise.h"

enum { DS64_TONE_RATE = 36000, DS64_NOISE_RATE = 48000 };

typedef struct {
    unsigned voice, offset, frames;
} Ds64TonePatch;

typedef struct {
    unsigned voice, offset, frames;
    float peak, quiet;
} Ds64NoisePatch;

/* tools/ds64_bank.c emits these definitions into the build directory.
 * Offsets count frames. Each pitched sound has a zero interpolation guard. */
extern const Ds64TonePatch ds64_tone_patches[DS64_TONE_COUNT];
extern const Ds64NoisePatch ds64_noise_patches[DS64_NOISE_COUNT];
extern const int16_t ds64_tone_wave[];
extern const int8_t ds64_noise_wave[];
extern const float ds64_unpack[255];

#endif
