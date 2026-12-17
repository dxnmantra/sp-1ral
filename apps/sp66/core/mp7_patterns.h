#ifndef MP7_PATTERNS_H
#define MP7_PATTERNS_H

#include "mp7_voices.h"

enum Mp7Pattern {
    MP7_WALTZ, MP7_SAMBA, MP7_MAMBO, MP7_RUMBA, MP7_TANGO,
    MP7_BOSSA_NOVA, MP7_ROCK_1, MP7_ROCK_3, MP7_MARCH_2_4, MP7_SWING,
    MP7_JAZZ_WALTZ, MP7_MERINGUE, MP7_CHA_CHA, MP7_BEGUINE, MP7_HABANERA,
    MP7_SLOW_ROCK, MP7_ROCK_2, MP7_ROCK_4, MP7_MARCH_6_8, MP7_LATIN_SWING,
    MP7_PATTERN_COUNT
};

extern const char *const mp7_names[MP7_PATTERN_COUNT];

/* 24 ticks per quarter. Bars and ticks are zero-based. */
unsigned mp7_ticks(unsigned pattern);
uint32_t mp7_events(unsigned pattern, unsigned bar, unsigned tick);

/* Bit n selects rhythm n. All buttons share one rhythm counter. */
unsigned mp7_layer_ticks(uint32_t patterns);
uint32_t mp7_layer_events(uint32_t patterns, unsigned bar, unsigned tick);

#endif
