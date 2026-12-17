#ifndef DS64_PATTERNS_H
#define DS64_PATTERNS_H

#include "ds64_voices.h"

enum { DS64_PATTERN_COUNT = 64 };
extern const char *const ds64_names[DS64_PATTERN_COUNT];

// Panel order, four variations per rhythm. Time is in MIDI clocks (24 PPQN).
int ds64_observed(unsigned id);
int ds64_triplet(unsigned id);
unsigned ds64_ticks(unsigned id);
uint32_t ds64_events(unsigned id, unsigned bar, unsigned tick);

#endif
