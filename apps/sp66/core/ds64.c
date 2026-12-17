#include "ds64.h"

#define K DS64_BIT(DS64_KICK)
#define A (K | DS64_KICK_ACCENT)
#define S DS64_BIT(DS64_SNARE)
#define Q (S | DS64_SNARE_SOFT)
#define H DS64_BIT(DS64_HAT)
#define O DS64_BIT(DS64_OPEN)
#define T DS64_BIT(DS64_TOM)
#define L DS64_BIT(DS64_LOW)
#define B DS64_BIT(DS64_HIGH)
#define M DS64_BIT(DS64_MID)
#define R DS64_BIT(DS64_RIDE)

void ds64_balance(Ds64 *d, float balance)
{
    /* The kick survives at both stops. Drums and cymbals fade in
     * opposite directions and rise slightly past the centre. */
    float b = 2.f * balance - 1.f;
    for (unsigned i = 0; i < DS64_VOICE_COUNT; ++i) {
        float x = (DS64_BIT(i) & (S | T | L | B | M | DS64_BIT(DS64_RIM))) ? -b : b;
        d->gain[i] = 1.f + (x < 0.f ? x : .25f * x);
    }
    d->gain[DS64_KICK] = 1.f - .40f * (b < 0.f ? -b : b);
}

void ds64_init(Ds64 *d, float rate, uint32_t seed)
{
    ds64_tone_init(&d->tone, rate, seed);
    ds64_noise_init(&d->noise, rate, seed);
    ds64_balance(d, 0.5f);
}

void ds64_reset(Ds64 *d)
{
    ds64_tone_reset(&d->tone);
    ds64_noise_reset(&d->noise);
}

void ds64_hit(Ds64 *d, uint32_t mask)
{
    ds64_tone_hit(&d->tone, mask, d->gain);
    ds64_noise_hit(&d->noise, mask, d->gain);
}

/* The two output channels in the recording compress independently,
 * especially on a kick + snare. Round the peaks before summing to mono. */
static float limit(float x)
{
    const float knee = .35f, width = .22f;
    float z = x < 0.f ? -x : x;
    if (z <= knee) return x;
    z -= knee;
    if (z > width) z = width;
    z = knee + z * (1.f - z * (.5f / width));
    return x < 0.f ? -z : z;
}

void ds64_render(Ds64 *d, float *mid, float *side, size_t frames)
{
    enum { BLOCK = 64 };
    for (size_t offset = 0; offset < frames; offset += BLOCK) {
        float l[BLOCK] = {0}, r[BLOCK] = {0};
        size_t n = frames - offset < BLOCK ? frames - offset : BLOCK;
        ds64_tone_render(&d->tone, l, r, n);
        ds64_noise_render(&d->noise, l, r, n);
        for (size_t i = 0; i < n; ++i) {
            float a = limit(l[i]), b = limit(r[i]);
            mid[offset+i] = a + b;
            if (side)
                side[offset+i] = a - b;
        }
    }
}

uint32_t ds64_intro(unsigned id, unsigned tick)
{
    if (tick >= ds64_ticks(id))
        return 0;
    if (tick < 48)
        return tick % 24 == 0 ? A : 0;
    /* The Slow Rock recording spaces each snare double four clocks
     * apart. Use that spacing on the other triplet rhythms as well. */
    unsigned gap = ds64_triplet(id) ? 4 : 2;
    return tick % 24 == 0 || tick % 24 == gap ? S : 0;
}

/* Indexed by MIDI clock. Each fill replaces the regular score for one bar.
 * The source and assignments for unauditioned buttons are in docs/ds64-mix.md. */
enum Fill { FUNK, BEAT16_A, BEAT16_B, DISCO_A, DISCO_B, LATIN, SAMBA, SLOW };
static const uint32_t fills[][96] = {
    [FUNK] = {
        [0]=K, [6]=S|H, [18]=S, [24]=T, [26]=T, [30]=T, [36]=K, [48]=H,
        [54]=Q, [56]=Q, [66]=T, [72]=T, [74]=T, [78]=L, [84]=T|Q, [90]=L|Q
    },
    [BEAT16_A] = {
        [0]=K|O, [6]=S, [18]=K, [24]=S|O, [26]=S, [30]=K, [36]=S, [38]=S, [42]=K,
        [48]=O, [54]=T, [66]=T, [72]=L|O, [74]=L, [78]=L, [84]=K, [90]=L
    },
    [BEAT16_B] = {
        [0]=K|H, [12]=S, [14]=S, [24]=T|O, [30]=T, [36]=K, [42]=L, [48]=O,
        [54]=B, [56]=B, [66]=B, [72]=T|O, [78]=T, [84]=L, [90]=L
    },
    [DISCO_A] = {
        [0]=K|H, [18]=A|O|Q, [20]=Q, [36]=K|H|Q, [38]=Q,
        [72]=A|O|S, [74]=Q, [78]=T, [84]=L
    },
    [DISCO_B] = {
        [0]=K|H, [12]=O|Q, [14]=Q, [24]=T, [30]=T, [36]=K|O|L,
        [48]=T, [54]=T, [60]=A|O|S, [66]=K|Q, [72]=L, [78]=T, [84]=O|L, [90]=T
    },
    [LATIN] = {
        [0]=K|H|DS64_BIT(DS64_COW), [12]=B, [24]=B, [36]=B, [48]=B,
        [60]=M|S|H, [72]=M|S|H, [84]=M|S|H
    },
    [SAMBA] = {
        [0]=K|O, [12]=S, [18]=S, [24]=T, [30]=T, [36]=L, [42]=L,
        [48]=K|Q, [54]=Q, [60]=B, [66]=B, [72]=L, [78]=L, [84]=T, [90]=T
    },
    [SLOW] = {
        [0]=K|R, [24]=Q, [32]=Q, [40]=S, [48]=A,
        [56]=T, [60]=T, [64]=T, [72]=L, [80]=L, [88]=K|O
    }
};

uint32_t ds64_fill(unsigned id, unsigned bar, unsigned tick)
{
    static const uint8_t map[16] = {
        SLOW, DISCO_A, DISCO_A, SLOW, SLOW, SLOW, SLOW, SLOW,
        FUNK, BEAT16_A, DISCO_A, LATIN, LATIN, LATIN, SAMBA, SAMBA
    };
    if (id >= DS64_PATTERN_COUNT || tick >= 96)
        return 0;
    unsigned group = id / 4;
    if (group == 13 && tick == 0)
        return ds64_events(id, bar, tick);
    /* In the demo, regular phrase bars 2 and 4 use A, bars 1 and 3
     * use B. Our phrase starts at index zero after the intro. */
    unsigned fill = map[group];
    if ((group == 9 || group == 10) && bar % 2 == 0)
        ++fill;
    return fills[fill][tick];
}
