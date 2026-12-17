#include "mp7_patterns.h"

const char *const mp7_names[MP7_PATTERN_COUNT] = {
    "waltz", "samba", "mambo", "rumba", "tango",
    "bossa-nova", "rock-1", "rock-3", "march-2-4", "swing",
    "jazz-waltz", "meringue", "cha-cha", "beguine", "habanera",
    "slow-rock", "rock-2", "rock-4", "march-6-8", "latin-swing"
};

/* Two bars of the MP-7 counter. N and P are numbered and primed pulses
 * in the circuit diagram. N(1) = downbeat, P(1) = first sixteenth,
 * N(2) = first eighth, N(9) = next downbeat. Both bars share most lines. */
#define N(step) (UINT32_C(1) << (2u * ((step) - 1u)))
#define P(step) (N(step) << 1u)
#define BOTH(line) ((line) | ((line) << 16u))
#define QUARTERS BOTH(N(1) | N(3) | N(5) | N(7))
#define EIGHTHS  (QUARTERS | (QUARTERS << 2u))
#define BACKBEAT BOTH(N(3) | N(7))
#define BOSSA_BD BOTH(N(1) | N(4) | N(5) | N(8))
#define MAMBO_BD BOTH(N(1) | N(4) | N(5) | N(7))
#define RUMBA_BD BOTH(N(1) | N(5) | N(7))
#define DOUBLE_CO BOTH(N(7) | N(8))
#define CLAVE (N(1) | N(4) | N(7) | N(11) | N(13))
#define SWING_CY (QUARTERS | BOTH(P(4) | P(8)))

#define BD MP7_KICK
#define CO MP7_CONGA
#define LB MP7_BONGO_LOW
#define SB MP7_BONGO_HIGH
#define CL MP7_CLAVE
#define CB MP7_COWBELL
#define RS MP7_RIM
#define SD1 MP7_SNARE
#define SD2 MP7_SNARE2
#define CY1 MP7_CYMBAL
#define CY2 MP7_CYMBAL2
#define HH MP7_MARACAS

/* See docs/mp7-rhythms.md for the score, wiring and recording checks. */
static const uint32_t pulses[MP7_PATTERN_COUNT][MP7_VOICE_COUNT] = {
    [MP7_WALTZ] = {[BD] = BOTH(N(1)), [CY1] = BOTH(N(1)), [SD2] = BACKBEAT},
    [MP7_SAMBA] = {
        [BD] = BOTH(N(1) | N(5)), [CO] = BOTH(N(7)), [HH] = EIGHTHS,
        [CB] = N(1) | N(3) | N(5) | N(6) | N(8) | N(10) | N(12) | N(14) | N(15)
    },
    [MP7_MAMBO] = {[BD] = MAMBO_BD, [CO] = DOUBLE_CO, [HH] = EIGHTHS, [CB] = QUARTERS},
    [MP7_RUMBA] = {
        [BD] = RUMBA_BD, [CO] = DOUBLE_CO, [HH] = EIGHTHS | BOTH(P(2)),
        [LB] = BOTH(N(1) | N(4) | N(5)), [SB] = BOTH(N(3) | N(6)), [CL] = CLAVE
    },
    [MP7_TANGO] = {[BD] = QUARTERS, [HH] = QUARTERS, [CY1] = BOTH(N(8)), [SD2] = BOTH(N(8))},
    [MP7_BOSSA_NOVA] = {
        [BD] = BOSSA_BD, [HH] = EIGHTHS, [RS] = N(1) | N(4) | N(7) | N(11) | N(14)
    },
    [MP7_ROCK_1] = {[BD] = BOSSA_BD, [HH] = EIGHTHS, [SD1] = BACKBEAT},
    [MP7_ROCK_3] = {
        [BD] = BOSSA_BD | BOTH(N(6)), [HH] = EIGHTHS,
        [SD1] = BACKBEAT, [SD2] = BOTH(P(4) | P(5))
    },
    [MP7_MARCH_2_4] = {[BD] = BOTH(N(1) | N(5)), [SD2] = BACKBEAT},
    [MP7_SWING] = {[BD] = QUARTERS, [CY2] = SWING_CY, [SD2] = BACKBEAT},
    [MP7_JAZZ_WALTZ] = {
        [BD] = BOTH(N(1)), [CY1] = BOTH(N(1)), [SD2] = BACKBEAT | BOTH(N(2))
    },
    [MP7_MERINGUE] = {
        [BD] = BOTH(N(1) | N(4) | N(5)), [CO] = BOTH(N(7)), [HH] = EIGHTHS,
        [CB] = BOTH(N(1) | N(4) | N(5)) | N(10)
    },
    [MP7_CHA_CHA] = {
        [BD] = MAMBO_BD, [CO] = DOUBLE_CO, [HH] = EIGHTHS,
        [CB] = QUARTERS | BOTH(N(6)) | N(10)
    },
    [MP7_BEGUINE] = {
        [BD] = RUMBA_BD, [CO] = DOUBLE_CO, [HH] = EIGHTHS & ~BOTH(N(3)),
        [LB] = RUMBA_BD, [SB] = BOTH(N(2) | N(4) | N(6) | N(8)), [CY1] = BOTH(N(2))
    },
    [MP7_HABANERA] = {[BD] = MAMBO_BD, [HH] = MAMBO_BD, [CY1] = BOTH(N(1))},
    [MP7_SLOW_ROCK] = {[BD] = BOSSA_BD, [HH] = UINT32_MAX, [RS] = BACKBEAT},
    [MP7_ROCK_2] = {[BD] = BOSSA_BD, [HH] = EIGHTHS, [SD1] = BOTH(N(3) | N(6))},
    [MP7_ROCK_4] = {
        [BD] = BOTH(N(1) | N(5) | N(7) | N(8)), [HH] = EIGHTHS,
        [SD1] = BOTH(N(3) | N(6)), [SD2] = BOTH(P(4) | N(8))
    },
    [MP7_MARCH_6_8] = {[BD] = QUARTERS, [CY2] = EIGHTHS},
    [MP7_LATIN_SWING] = {
        [BD] = RUMBA_BD, [CO] = BOTH(N(7) | P(8)), [SB] = BOTH(N(3)), [CY2] = SWING_CY
    }
};

#define SELECT(n) (UINT32_C(1) << (n))
#define WALTZES (SELECT(MP7_WALTZ) | SELECT(MP7_JAZZ_WALTZ))
#define TRIPLETS (SELECT(MP7_MARCH_2_4) | SELECT(MP7_MARCH_6_8) | SELECT(MP7_SLOW_ROCK))

unsigned mp7_layer_ticks(uint32_t patterns)
{
    return (patterns & WALTZES) ? 72 : 96;
}

/* The three fader voices run from the common counter regardless of how
 * many buttons are down. GUI is gated for a fraction of the beat. */
static uint32_t extras(unsigned beat, unsigned tick, unsigned subdivision)
{
    uint32_t hits = 0;
    if (beat == 3 && tick == 0)
        hits |= MP7_BIT(MP7_QUIJADA);
    if (tick == 0 || tick == subdivision * 2)
        hits |= MP7_BIT(MP7_TAMBOURINE);

    if (!(beat & 1u)) {
        if (tick == 0)
            hits |= MP7_GUIRO_HOLD | MP7_BIT(MP7_GUIRO);
        if (tick == (subdivision == 6 ? 15u : 16u))
            hits |= MP7_GUIRO_OFF;
    } else {
        if (tick == 0 || (subdivision == 6 && tick == 12))
            hits |= MP7_GUIRO_HOLD | MP7_BIT(MP7_GUIRO_SHORT);
        if (tick == subdivision / 2 || (subdivision == 6 && tick == 15))
            hits |= MP7_GUIRO_OFF;
    }
    return hits;
}

uint32_t mp7_layer_events(uint32_t patterns, unsigned bar, unsigned tick)
{
    if (!patterns || patterns >> MP7_PATTERN_COUNT || tick >= mp7_layer_ticks(patterns))
        return 0;

    const unsigned subdivision = (patterns & TRIPLETS) ? 8 : 6;
    unsigned beat = tick / 24;
    tick %= 24;
    /* Waltz feedback advances the counter past the second quarter.
     * Its leading edge still fires (including the snare on N(3)). */
    if ((patterns & WALTZES) && beat != 0)
        ++beat;
    uint32_t hits = extras(beat, tick, subdivision);
    if (tick % subdivision)
        return hits;

    unsigned step = (bar & 1u) * 16u + 4u * beat + tick / subdivision;
    uint32_t now = UINT32_C(1) << step;
    if ((patterns & WALTZES) && beat == 2 && tick == 0)
        now |= now >> 4;
    /* March / Slow Rock feedback collapses the last two sixteenths
     * into the final triplet position. */
    if (subdivision == 8 && tick == 16)
        now |= now << 1;
    for (unsigned i = 0; patterns; ++i, patterns >>= 1) {
        if (patterns & 1u)
            for (unsigned voice = 0; voice < MP7_VOICE_COUNT; ++voice)
                if (pulses[i][voice] & now)
                    hits |= MP7_BIT(voice);
    }
    if ((hits & MP7_BIT(HH)) && !(hits & MP7_BIT(MP7_TAMBOURINE)))
        hits |= MP7_HAT_ACCENT;
    return hits;
}

unsigned mp7_ticks(unsigned pattern)
{
    return pattern < MP7_PATTERN_COUNT ? mp7_layer_ticks(SELECT(pattern)) : 0;
}

uint32_t mp7_events(unsigned pattern, unsigned bar, unsigned tick)
{
    return pattern < MP7_PATTERN_COUNT ? mp7_layer_events(SELECT(pattern), bar, tick) : 0;
}
