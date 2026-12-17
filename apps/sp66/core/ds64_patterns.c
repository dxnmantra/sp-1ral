#include "ds64_patterns.h"

#define FAMILY(name) name "-1", name "-2", name "-3", name "-4"
const char *const ds64_names[DS64_PATTERN_COUNT] = {
    FAMILY("waltz"), FAMILY("tango"), FAMILY("march"),
    FAMILY("swing-fox"), FAMILY("boogie"), FAMILY("swing-rock"),
    FAMILY("slow-rock"), FAMILY("blues-rock"), FAMILY("funk"),
    FAMILY("16-beat"), FAMILY("disco"), FAMILY("beguine-rhumba"),
    FAMILY("cha-cha"), FAMILY("latin"), FAMILY("bossa-nova"),
    FAMILY("samba"),
};

#define K DS64_BIT(DS64_KICK)
#define A (K | DS64_KICK_ACCENT)
#define S DS64_BIT(DS64_SNARE)
#define s (S | DS64_SNARE_SOFT)
#define H DS64_BIT(DS64_HAT)
#define h (H | DS64_HAT_SOFT)
#define X DS64_BIT(DS64_SHAKER)
#define q (X | DS64_SHAKER_SOFT)
#define x DS64_BIT(DS64_BRUSH)
#define BL DS64_BIT(DS64_BELL)
#define LB DS64_BIT(DS64_LOW_BELL)
#define O DS64_BIT(DS64_OPEN)
#define R DS64_BIT(DS64_RIDE)
#define CP DS64_BIT(DS64_CLAP)
#define B DS64_BIT(DS64_HIGH)
#define M DS64_BIT(DS64_MID)
#define L DS64_BIT(DS64_LOW)
#define CW DS64_BIT(DS64_COW)
#define RS DS64_BIT(DS64_RIM)
#define WB DS64_BIT(DS64_BLOCK)
#define CL DS64_BIT(DS64_CLAVE)
#define TB DS64_BIT(DS64_TAMB)

enum { ARRANGED, OBSERVED };
typedef struct {
    uint8_t observed, bars;
    uint32_t score[32];
} Pattern;

// One row covers two beats. Four variations per family in LED order.
// OBSERVED includes partial transcriptions. See docs/ds64-rhythms.md.
static const Pattern patterns[DS64_PATTERN_COUNT] = {
    // waltz
    {ARRANGED, 1, {
        K, 0, 0, WB, 0, WB, 0, 0,
        K, 0, 0, WB, 0, WB, 0, 0,
    }},
    {OBSERVED, 1, {
        K|R, 0, 0, s|x, 0, s|x, 0, 0,
        K|R, 0, 0, s|x, 0, s|x, 0, 0,
    }},
    {ARRANGED, 1, {
        K|H, 0, 0, s|h, 0, s|h, 0, 0,
        K|H, 0, h, s|h, 0, s|h, 0, h,
    }},
    {ARRANGED, 1, {
        K|CW|R, 0, 0, s|CP|R|TB, 0, s|CP|R, 0, 0,
        K|CW|R, 0, s, s|CP|R|TB, 0, s|CP|R, 0, M,
    }},
    // tango
    {ARRANGED, 1, {
        K|H, 0, 0, 0, K|H, 0, 0, 0,
        K|H, 0, 0, 0, K|H, 0, WB, 0,
    }},
    {OBSERVED, 2, {
        K|H|s, 0, 0, 0, K|H|s, 0, 0, 0,
        K|H|s, 0, 0, 0, K|H|s, 0, S, 0,
        K|H|s, 0, 0, 0, K|H|s, 0, 0, 0,
        K|H|s, 0, 0, 0, K|H|s, 0, s, s,
    }},
    {ARRANGED, 1, {
        K|H|s, 0, h, 0, K|H|s, 0, h, 0,
        K|H|s, 0, h, K, K|H|s, 0, S|h, s,
    }},
    {ARRANGED, 2, {
        K|s|R, 0, 0, s, K|s|R|CP, 0, 0, 0,
        K|s|R, 0, 0, 0, K|s|R|CP, 0, S|CP, 0,
        K|s|R, 0, 0, s, K|s|R|CP, 0, 0, s,
        K|s|R, 0, 0, K, K|s|R|CP, 0, s, s,
    }},
    // march
    {ARRANGED, 1, {
        A|S, 0, s, 0, A|S, 0, s, S,
        A|S, 0, s, 0, A|S, 0, s, S,
    }},
    {OBSERVED, 2, {
        A|S|R, 0, s|TB, 0, A|S, 0, s|TB, S,
        A|S|R, 0, s|TB, 0, A|S, 0, s|TB, S,
        A|S|R, 0, S|TB, S, A|S|R, S, S|TB, S,
        A|S|R, 0, S|TB, 0, A|S, 0, s|TB, S,
    }},
    {ARRANGED, 1, {
        A|S|H, 0, s|h, 0, A|S|H, 0, s|h, S,
        A|S|H, 0, s|h, s, A|S|H, 0, S|h, S,
    }},
    {ARRANGED, 2, {
        A|S|R, 0, s|TB, S, A|S|CP, 0, s|TB, S,
        A|S|R, 0, s|TB, S, A|S|CP, 0, s|TB, S,
        A|S|R, 0, S|TB, S, A|S|CP|R, S, S|TB, S,
        A|S|R, 0, S|TB, 0, A|S|CP, 0, s|TB, S,
    }},
    // swing-fox
    {ARRANGED, 1, {
        R, 0, 0, 0, R, 0, 0, R,
        R, 0, 0, 0, R, 0, 0, R,
    }},
    {OBSERVED, 1, {
        R, 0, 0, 0, R|TB, 0, 0, R,
        R, 0, 0, 0, R|TB, 0, 0, R,
    }},
    {ARRANGED, 1, {
        K|R, 0, 0, 0, WB|R|TB, 0, 0, R,
        K|R, 0, 0, 0, WB|R|TB, 0, 0, R,
    }},
    {ARRANGED, 2, {
        K|R, 0, 0, 0, s|R|TB, 0, 0, R,
        K|R, 0, 0, s, s|R|TB, 0, 0, K|R,
        K|R, 0, 0, 0, s|R|TB, 0, 0, R,
        K|R, 0, s, 0, s|R|TB, 0, 0, R,
    }},
    // boogie
    {OBSERVED, 2, {
        K|R, 0, 0, 0, s|R, 0, 0, R,
        K|R, 0, 0, 0, s|R, 0, 0, R,
        K|R, 0, 0, 0, s|R, 0, 0, R,
        K|R, 0, 0, 0, s|R, 0, 0, K|R,
    }},
    {OBSERVED, 1, {
        K|O, 0, 0, 0, WB|H|TB, 0, 0, H,
        K|O, 0, 0, 0, H|s, 0, 0, H|s,
    }},
    {ARRANGED, 1, {
        K|O, 0, 0, 0, H|s|TB, 0, 0, K|h,
        K|O, 0, 0, 0, H|s, 0, 0, H|s,
    }},
    {ARRANGED, 2, {
        K|CW|R, 0, 0, 0, S|R|CP|TB, 0, 0, K|R,
        K|CW|R, 0, 0, M, S|R|CP|TB, 0, 0, s|R,
        K|CW|R, 0, 0, 0, S|R|CP|TB, 0, 0, K|R,
        K|CW|R, 0, 0, B, S|R|CP|TB, 0, 0, M|R,
    }},
    // swing-rock
    {ARRANGED, 1, {
        K|H, 0, 0, h, WB|H, 0, 0, K|h,
        K|H, 0, 0, h, WB|H, 0, 0, K|h,
    }},
    {OBSERVED, 1, {
        K|H, 0, 0, h, H|s|CP|TB, 0, 0, K|h,
        K|H, 0, 0, h, H|s|CP|TB, 0, 0, K|h,
    }},
    {ARRANGED, 2, {
        K|H, 0, 0, h, H|S|TB, 0, 0, K|h,
        K|H, 0, 0, h, H|S|TB, 0, 0, K|O,
        K|H, 0, 0, h|s, H|S|TB, 0, 0, K|h,
        K|H, 0, 0, K|h, H|S|TB, 0, 0, K|O,
    }},
    {ARRANGED, 1, {
        K|CW|R, 0, 0, R, B|S|R|CP|TB, 0, 0, K|M|R,
        K|CW|R, 0, 0, R, S|R|CP|TB, 0, 0, K|R,
    }},
    // slow-rock
    {OBSERVED, 1, {
        K|H, h, 0, h, WB|H|TB, h, 0, K|h,
        K|H, h, 0, h, WB|H|TB, h, 0, K|h,
    }},
    {OBSERVED, 2, {
        K|H, h, 0, h, H|S|TB, h, 0, K|h,
        K|H, h, 0, h, H|S|TB, K|h, 0, K|h,
        K|H, h, 0, h, H|S|TB, h, 0, K|h,
        K|H, h, 0, h, H|S|TB, h, 0, K|h,
    }},
    {OBSERVED, 2, {
        K|H, h, h, h, H|S|TB, h, 0, K|h,
        K|H, h, h, h, H|S|TB, h, 0, h,
        K|H, h, h, h, H|S|TB, h, 0, K|h,
        K|H, h, h, h, H|S|TB, K|h, 0, K|h,
    }},
    {OBSERVED, 2, {
        K|R, R, R, R, B|S|R|TB, R, 0, K|M|R,
        K|R, R, R, R, S|R|TB, M|R, 0, B|R,
        K|R, R, R, R, B|S|R|TB, R, 0, K|M|R,
        K|R, R, R, R, S|R|TB, 0, K|M|R, 0,
    }},
    // blues-rock
    {OBSERVED, 1, {
        K|H, 0, h, 0, WB|H, 0, K|h, 0,
        K|H, 0, h, 0, WB|H, 0, h, 0,
    }},
    {OBSERVED, 1, {
        K|H, 0, h, 0, H|s, 0, K|h, 0,
        K|H, 0, h, 0, H|s, 0, K|O, 0,
    }},
    {OBSERVED, 2, {
        K|H, 0, h, 0, RS|H|s, 0, K|h, 0,
        H, 0, K|h, 0, M|H|s, 0, K|M|O, 0,
        K|H, 0, h|s, 0, RS|H|s, 0, K|h, 0,
        K|H, 0, K|B|h, 0, M|H|s, 0, K|B|O, 0,
    }},
    {OBSERVED, 2, {
        K|CW|R, 0, R, 0, RS|CW|s|R|CP|TB, 0, K|R, 0,
        K|CW|R, 0, R, 0, M|CW|s|R|CP|TB, 0, K|M|R, 0,
        K|CW|R, 0, R, 0, RS|CW|s|R|CP|TB, 0, K|R, 0,
        K|CW|R, 0, B|R, 0, M|CW|s|R|CP|TB, 0, K|M|R, 0,
    }},
    // funk
    {OBSERVED, 2, {
        K|H, K, h, 0, H, 0, K|h, 0,
        H, 0, K|h, 0, H|S, 0, h, 0,
        K|H, 0, h, K, H, 0, K|h, 0,
        H, 0, K|h, 0, H|S, 0, h, 0,
    }},
    {OBSERVED, 1, {
        K|H, 0, h, 0, H|S, K, h, 0,
        H, 0, K|h, 0, H|S, 0, h, K,
    }},
    {OBSERVED, 2, {
        K|CW|H|x, 0, h|x, x, CW|H|S|x|CP, K, h|x, x,
        CW|H|x, 0, K|h|x, x, CW|H|S|x|CP, 0, h|x, K|x,
        K|CW|H|x, 0, h|x, x, CW|H|S|x|CP, K, h|x, x,
        CW|H|x, 0, K|h|x, x, CW|H|S|x|CP, CW, h|x, K|x,
    }},
    {OBSERVED, 2, {
        K|O, K, 0, K, O|S|CP, 0, K, K,
        O, 0, K, 0, O|S|CP, K, 0, K,
        K|O, 0, K, 0, O|S|CP, K, 0, K,
        O, s, K, K, O|S|CP, 0, K|L, 0,
    }},
    // 16-beat
    {OBSERVED, 2, {
        K|H, h, h, h, H|S, h, h, K|h,
        K|H, h, h, h, H|S, h, O, 0,
        K|H, h, h, h, H|S, h, h, K|h,
        K|H, h, h, h, H|S, h, h, K|h,
    }},
    {OBSERVED, 2, {
        K|H, K|h, h, h, H|S, h, K|h, K|h,
        H, h, h, h, H|S|CP, h, O, K,
        K|H, K|h, h, h, H|S, h, K|h, K|h,
        H, h, h, h, H|S|CP, h, O, 0,
    }},
    {OBSERVED, 2, {
        K|H, h|s, h, K|h, H|S|CP, h, h, K|h,
        K|H, h, K|h, h, H|S|CP, K|h, O, K,
        K|H, h|s, h, K|h, H|S|CP, h, h, K|h,
        K|H, h, K|h, h, H|S|CP, h, O, 0,
    }},
    {OBSERVED, 2, {
        K|h, h, B|O, 0, h|S, h, M|O, K|M,
        K|h, h, B|O, 0, h|S, K|h, M|O, K|M,
        K|h, h, B|O, K, h|S, B|h, M|O, M,
        K|h, h, B|O, K, h|S, h, M|O, M,
    }},
    // disco
    {OBSERVED, 1, {
        K|H, 0, O, 0, A|H|S, 0, O, 0,
        K|H, 0, O, 0, A|H|S, 0, O, 0,
    }},
    {OBSERVED, 1, {
        K|H, 0, O, 0, A|H|S|CP, 0, O, 0,
        K|H, 0, O, 0, A|H|S|CP, 0, O, 0,
    }},
    {OBSERVED, 2, {
        K|H, B, O, 0, A|H|S, 0, M|O, 0,
        K|H, 0, O, B, A|H|S, 0, M|O, M,
        K|H, B, O, 0, A|H|S, 0, M|O, 0,
        K|B|H, 0, O, B, A|H|S, 0, M|O, M,
    }},
    {OBSERVED, 2, {
        K|CW|H, B|h, O, 0, A|CW|H|S|CP, h, M|O, 0,
        K|CW|H, h, O, B, A|L|CW|H|S|CP, CW|h, M|O, M,
        K|CW|H, B|h, O, B, A|CW|H|S|CP, B|h, M|O, 0,
        K|B|CW|H, M|h|s, O, M, A|M|L|CW|H|S|CP, B|CW|h, B|O, 0,
    }},
    // beguine-rhumba
    {OBSERVED, 1, {
        K|H, 0, H, H, H, 0, K|H, 0,
        K|H, 0, H, 0, H, 0, H, 0,
    }},
    {OBSERVED, 1, {
        K|R, 0, R, R, RS|R|TB, 0, K|WB|R, 0,
        K|R, 0, RS|R, M, R|TB, 0, M|R, 0,
    }},
    {OBSERVED, 2, {
        K|WB|H, 0, H, H, H, 0, K|WB|H, 0,
        H, 0, WB|H, 0, K|H, 0, H, 0,
        K|H, 0, H, H, WB|H, 0, K|H, 0,
        WB|H, 0, H, 0, K|H, 0, H, 0,
    }},
    {ARRANGED, 1, {
        K|WB|CW|R, 0, R, R, RS|R|CP|TB, 0, K|WB|R, 0,
        K|R, 0, RS|WB|R, M, R|CP|TB, 0, M|R, 0,
    }},
    // cha-cha
    {OBSERVED, 1, {
        K|X|x, 0, q|x, 0, X|x, 0, q|x, 0,
        K|X|x, 0, q|x, 0, K|X|x, 0, q|x, 0,
    }},
    {ARRANGED, 1, {
        K|X, 0, x, 0, CW|X, 0, x, 0,
        K|X, 0, B|x, 0, K|M|CW|X, 0, M|x, 0,
    }},
    {ARRANGED, 1, {
        K|H, 0, h, 0, CW|RS|H|TB, 0, L|h, 0,
        K|H, RS, M|h, 0, K|M|CW|H|TB, 0, M|h, 0,
    }},
    {OBSERVED, 2, {
        K|CW|R|CP|BL, 0, BL, 0, BL|CW|RS|R|TB, 0, L, 0,
        K|CW|R|CP, 0, B, 0, K|M|CW|R|TB, 0, M, 0,
        K|CW|R|CP|BL, 0, BL, 0, BL|B|CW|R|TB, 0, L, 0,
        K|CW|R|CP, RS, M, 0, K|M|CW|R|TB, 0, M, 0,
    }},
    // latin
    {OBSERVED, 2, {
        CW|X, 0, RS|q, 0, CW|X|TB, 0, B|q, 0,
        B|CW|X, 0, M|q, 0, B|CW|X|TB, 0, B|q, 0,
        CW|X, 0, RS|q, 0, CW|X|TB, M, B|q, 0,
        B|CW|X, 0, B|q, 0, M|CW|X|TB, 0, M|q, 0,
    }},
    {OBSERVED, 2, {
        K|CW|H, 0, RS|h|LB, 0, CW|H|CP|TB|LB, 0, K|B|h|LB, 0,
        B|CW|H, 0, M|h|LB, 0, B|CW|H|CP|TB|LB, 0, B|h|LB, 0,
        K|CW|H, 0, RS|h|LB, 0, CW|H|CP|TB|LB, M, K|B|h|LB, 0,
        B|CW|H, 0, B|h|LB, 0, M|CW|H|CP|TB|LB, 0, M|h|LB, 0,
    }},
    {OBSERVED, 1, {
        K|H, 0, RS|O, 0, B|H, 0, K|M|O, M,
        K|H, 0, RS|O, 0, B|H, 0, K|M|O, M,
    }},
    {OBSERVED, 1, {
        K|CW|H, 0, RS|O|LB, 0, B|L|CW|H|CP|LB, 0, K|M|O|LB, M,
        K|CW|H, 0, RS|O|LB, 0, B|L|CW|H|CP|LB, 0, K|M|O|LB, M,
    }},
    // bossa-nova
    {ARRANGED, 2, {
        K|WB|H, 0, h, 0, H, 0, K|WB|h, 0,
        K|H, 0, h, 0, WB|H, 0, K|h, 0,
        K|H, 0, WB|h, 0, H, 0, K|WB|h, 0,
        K|H, 0, WB|h, 0, H, 0, K|h, 0,
    }},
    {OBSERVED, 2, {
        K|WB|H|x, 0, h|x, 0, B|H|x|TB, 0, K|WB|h|x, 0,
        K|H|x, 0, h|x, 0, M|WB|H|x|TB, 0, K|M|h|x, 0,
        K|H|x, 0, WB|h|x, 0, B|WB|H|x|TB, 0, K|h|x, 0,
        K|H|x, 0, RS|WB|h|x, 0, M|H|x|TB, 0, K|M|h|x, 0,
    }},
    {OBSERVED, 2, {
        K|WB|R, 0, R, 0, WB|R|TB, 0, K|R, 0,
        K|WB|R, 0, WB|R, 0, R|TB, 0, K|R, 0,
        K|R, 0, WB|R, 0, R|TB, 0, K|WB|R, 0,
        K|R, 0, WB|R, 0, WB|R|TB, 0, K|R, 0,
    }},
    {OBSERVED, 2, {
        K|R, 0, R, 0, B|R|CP|TB|LB, 0, K|R|BL, 0,
        K|R, 0, R|BL, 0, M|R|CP|TB, 0, K|M|R|LB, M,
        K|R|LB, 0, R, 0, B|R|CP|TB, 0, K|R|LB, 0,
        K|R|BL, 0, R|BL, 0, M|R|CP|TB, 0, K|M|R, 0,
    }},
    // samba
    {OBSERVED, 1, {
        K|X, q, X|TB, K|q, K|X, TB|q, X, q,
        K|X|TB, q, X, K|TB|q, K|X, TB|q, X, q,
    }},
    {OBSERVED, 2, {
        K|CW|H|x|CL, h, CW|H|x|TB, K|h|CL, K|CW|H|x|CL, CW|h|x|TB, H, CW|h|x,
        K|H|CL|TB, CW|h|x, H, K|CW|h|x|CL|TB, K|H|CL, CW|h|x|TB, CW|H|x, h,
        K|CW|H|x|CL, h, CW|H|x|TB, K|h|CL, K|CW|H|x|CL, CW|h|x|TB, H, CW|h|x,
        K|H|CL|TB, CW|h|x, H, K|CW|h|x|CL|TB, K|H|CL, CW|h|x|TB, CW|H|x|CL, h|CL,
    }},
    {OBSERVED, 1, {
        K|CW|H|x, h, B|CW|H|x|TB|BL, K|h|BL, K|CW|H|x, CW|h|x|TB|LB, M|H, M|CW|h|x|LB,
        K|H|TB, CW|h|x|BL, B|H, K|CW|h|x|TB|BL, K|H, CW|h|x|TB|LB, M|CW|H|x, M|h|LB,
    }},
    {OBSERVED, 1, {
        K|CW|h|x, h, B|CW|O|x, K, K|L|CW|h|x|CP, CW|h|x, M|O, M|CW|x,
        K|h, CW|h|x, B|O, K|CW|x, K|L|h|CP, CW|h|x, M|CW|O|x, M,
    }},
};

int ds64_observed(unsigned id)
{
    return id < DS64_PATTERN_COUNT && patterns[id].observed;
}

unsigned ds64_ticks(unsigned id)
{
    return id < DS64_PATTERN_COUNT ? 96 : 0;
}

int ds64_triplet(unsigned id)
{
    unsigned family = id / 4;
    return family == 0 || (family >= 3 && family <= 6);
}

// Extra strokes of the six-note rolls between clocks 84 and 94.
// Tango and March already have strokes at 84 and 90 in the table.
static uint32_t ornament(unsigned id, unsigned bar, unsigned tick)
{
    if (id == 1 && bar % 4 == 1 && tick == 60)
        return s | x;
    if (tick < 84 || tick % 2 || bar % 2 == 0)
        return 0;
    if (id == 1 && bar % 4 == 3)
        return s;
    if (id == 5 || id == 7)
        return s;
    if (id == 9 || id == 11)
        return tick < 90 ? s : S;
    return 0;
}

uint32_t ds64_events(unsigned id, unsigned bar, unsigned tick)
{
    if (tick >= ds64_ticks(id))
        return 0;
    const Pattern *pattern = &patterns[id];
    const unsigned phase = tick % 24;
    uint32_t extra = ornament(id, bar, tick);
    unsigned column;
    if (ds64_triplet(id)) {
        // Positions within a swing beat are clocks 0, 8, 12 and 16.
        switch (phase) {
        case 0:  column = 0; break;
        case 8:  column = 1; break;
        case 12: column = 2; break;
        case 16: column = 3; break;
        default: return extra;
        }
    } else {
        if (phase % 6)
            return extra;
        column = phase / 6;
    }
    unsigned pos = 4 * (tick / 24) + column;
    if (pattern->bars == 2 && (bar & 1u))
        pos += 16;
    return pattern->score[pos] | extra;
}
