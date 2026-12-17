#ifndef DS64_VOICES_H
#define DS64_VOICES_H

#include <stdint.h>

enum Ds64Voice {
    DS64_KICK, DS64_HIGH, DS64_MID, DS64_LOW, DS64_COW, DS64_RIM, DS64_BLOCK,
    DS64_HAT, DS64_OPEN, DS64_SNARE, DS64_SHAKER, DS64_RIDE, DS64_CLAP,
    DS64_CLAVE, DS64_TAMB, DS64_TOM, DS64_BELL, DS64_BRUSH, DS64_LOW_BELL,
    DS64_VOICE_COUNT
};

#define DS64_BIT(v) (UINT32_C(1) << (v))
/* Upper bits carry articulations of the corresponding sounding voice. */
#define DS64_KICK_ACCENT DS64_BIT(24)
#define DS64_HAT_SOFT DS64_BIT(25)
#define DS64_SNARE_SOFT DS64_BIT(26)
#define DS64_SHAKER_SOFT DS64_BIT(27)

#endif
