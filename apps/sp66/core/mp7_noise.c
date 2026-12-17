#include "mp7_noise.h"

#include <math.h>
#include <string.h>

/* Gate trajectories measured on a Mini Pops 7. A zero Hz field keeps
 * the preceding tuning. Levels are RMS at the recording gain. */
typedef struct { float ms, rms, hz, q; } Point;

static const Point curve[MP7_NOISE_COUNT][MP7_GATE_POINTS] = {
    { /* SD1, the hard backbeat */
        {0, 0, 5100, .67f}, {.20f, .066f, 0, 0}, {2, .057f, 0, 0},
        {7, .045f, 5100, .80f}, {15, .037f, 4900, .85f},
        {31, .033f, 4520, .96f}, {55, .0263f, 4350, .93f},
        {91, .0163f, 4170, .90f}, {142, .0074f, 0, 0},
        {195, .0034f, 0, 0}, {269, .0010f, 0, 0}, {400, 0, 0, 0},
    }, { /* SD2, lighter with a rising noise band */
        {0, 0, 3540, .81f}, {.33f, .046f, 0, 0}, {1.12f, .055f, 0, 0}, {3, .049f, 0, 0},
        {11, .030f, 3760, .81f}, {21, .0225f, 0, 0},
        {43, .01435f, 4000, .84f}, {75, .0089f, 4220, .95f},
        {112, .00555f, 4530, 1.06f}, {166, .00288f, 4840, 1.18f},
        {230, .00125f, 5080, 1.30f}, {290, .00055f, 0, 0}, {399, 0, 0, 0},
    }, { /* CY1, the long cymbal in Waltz */
        {0, 0, 5890, 2.30f}, {.4f, 0, 0, 0}, {.88f, .059f, 0, 0},
        {4, .058f, 0, 0}, {15, .0365f, 0, 0}, {29, .027f, 0, 0},
        {91, .0174f, 0, 0}, {178, .010f, 0, 0}, {274, .0052f, 0, 0},
        {372, .0028f, 0, 0}, {481, .0012f, 0, 0}, {610, .00040f, 0, 0},
        {810, 0, 0, 0},
    }, { /* CY2, used in Swing */
        {0, 0, 5860, 2.18f}, {.30f, 0, 0, 0}, {1.5f, .0367f, 0, 0}, {14, .030f, 0, 0},
        {43, .0198f, 0, 0}, {72, .011f, 0, 0}, {106, .0051f, 0, 0},
        {138, .00255f, 0, 0}, {182, .0010f, 0, 0}, {235, .00030f, 0, 0},
        {320, 0, 0, 0},
    }, { /* HH. The noise opens a few ms after the snare transient. */
        {0, 0, 8200, .84f}, {2.8f, 0, 0, 0}, {3.55f, .032f, 0, 0},
        {4.5f, .040f, 0, 0}, {7, .040f, 0, 0}, {13, .0241f, 8510, .88f},
        {19, .01475f, 0, 0}, {27, .0072f, 0, 0}, {35, .00268f, 0, 0},
        {45, .00085f, 0, 0}, {56, .00018f, 0, 0}, {71, 0, 0, 0},
    }, { /* TAM. Bright strike, then the narrow resonant swell. */
        {0, 0, 4370, 108}, {.80f, .128f, 0, 0}, {3.55f, .052f, 4375, 87},
        {8, .0328f, 4377, 38}, {14, .0475f, 4388, 22},
        {23, .071f, 4438, 15.25f}, {31, .080f, 4476, 20},
        {43, .0515f, 4520, 31}, {58, .0258f, 4540, 46},
        {76, .0112f, 4555, 55}, {98, .0045f, 0, 0},
        {134, .0012f, 0, 0}, {190, 0, 0, 0},
    }
};

static const float peak[MP7_NOISE_COUNT] = {.487f, .199f, .172f, .117f, .123f, .207f};
static const float tilt[MP7_NOISE_COUNT] = {.245f, .28f, .225f, .225f, .344f, -.09f};
static const float curvature[MP7_NOISE_COUNT] = {0, 0, -.052f, -.018f, -.025f, -.32f};

/* For H = (1-z^-1)(1+p*z^-1+k*z^-2)/(1-a1*z^-1-a2*z^-2),
 * normalize the unit-variance white input using the AR(2) autocorrelation. */
static Mp7GatePoint point(float rate, float hz, float q, float p, float k, float rms)
{
    float w = 6.2831853f * fminf(hz / rate, .45f);
    float d = sinf(w) / (2*q);
    float a1 = 2*cosf(w) / (1+d), a2 = (d-1) / (1+d);
    float r1 = a1 / (1-a2), r2 = a1*r1 + a2;
    float r3 = a1*r2 + a2*r1;
    float b1 = p - 1, b2 = k - p, b3 = -k;
    float variance = (1 + b1*b1 + b2*b2 + b3*b3
                      + 2*(r1*(b1 + b1*b2 + b2*b3) + r2*(b2 + b1*b3) + r3*b3))
                     / (1-a1*r1-a2*r2);
    return (Mp7GatePoint){.a1 = a1, .a2 = a2, .gain = rms / sqrtf(variance)};
}

void mp7_noise_init(Mp7Noise *n, float rate, uint32_t seed)
{
    memset(n, 0, sizeof(*n));
    n->seed = seed ? seed : 1;
    for (unsigned v = 0; v < MP7_NOISE_COUNT; ++v) {
        float hz = 0, q = 0;
        unsigned last = 0;
        for (unsigned j = 0; j < MP7_GATE_POINTS; ++j) {
            Point a = curve[v][j];
            if (j && !a.ms) break;
            if (a.hz) { hz = a.hz; q = a.q; }
            Mp7GatePoint *p = &n->curve[v][j];
            *p = point(rate, hz, q, tilt[v], curvature[v], a.rms);
            if (j) {
                unsigned end = (unsigned)(a.ms * rate * .001f + .5f);
                p->frames = end > last ? end - last : 1;
                p->inverse = 1.0f / p->frames;
                last += p->frames;
            }
        }
    }

    /* The two snare triggers leak a bipolar pulse through the output stage.
     * Three damped modes and a fast return pole model the measured response. */
    static const float hz[] = {2804, 40.5f, 37.03f};
    static const float ms[] = {.1635f, .4282f, 5.0524f};
    for (unsigned i = 0; i < MP7_CLICK_MODES; ++i) {
        Mp7Click *c = &n->click[i];
        float w = 6.2831853f * hz[i] / rate;
        float decay = expf(-1000 / (rate * ms[i]));
        c->c = decay * cosf(w);
        c->s = decay * sinf(w);
        c->duration = (unsigned)(.010f * rate * ms[i]) + 1;
    }
    n->decay = expf(-1000 / (rate * .04825f));
}

void mp7_noise_reset(Mp7Noise *n)
{
    memset(n->gates, 0, sizeof(n->gates));
    for (unsigned i = 0; i < MP7_CLICK_MODES; ++i)
        n->click[i].left = 0;
    n->dc = n->previous = n->difference = n->older = 0;
}

/* Re-anchor each ramp exactly, including when a caller splits a block. */
static void next(Mp7Gate *g, const Mp7GatePoint *points)
{
    unsigned j = ++g->stage;
    if (j >= MP7_GATE_POINTS || !points[j].frames) {
        g->stage = 0;
        return;
    }
    const Mp7GatePoint *p = points + j;
    g->left = p->frames;
    g->a1 = p[-1].a1;
    g->a2 = p[-1].a2;
    g->gain = p[-1].gain * g->level;
    g->d1 = (p->a1 - g->a1) * p->inverse;
    g->d2 = (p->a2 - g->a2) * p->inverse;
    g->dg = (p->gain * g->level - g->gain) * p->inverse;
}

void mp7_noise_hit(Mp7Noise *n, uint32_t mask, const float *gains)
{
    float snare[2] = {0, 0};
    for (unsigned v = 0; v < MP7_NOISE_COUNT; ++v) {
        if (!(mask & MP7_BIT(v + MP7_SNARE))) continue;
        Mp7Gate *g = &n->gates[v];
        g->stage = g->left = 0;
        g->y = g->prev = 0;
        g->level = gains[v + MP7_SNARE] / peak[v];
        if (!g->level) continue;
        if (v < 2) snare[v] = g->level;
        if (v + MP7_SNARE == MP7_MARACAS) {
            /* Coincident gates measured in Rock 1 and Habanera. */
            if (mask & (MP7_BIT(MP7_SNARE) | MP7_BIT(MP7_CYMBAL)))
                g->level *= .74f;
            if (mask & MP7_HAT_ACCENT)
                g->level *= 1.51f;
        }
        next(g, n->curve[v]);
    }
    if (snare[0] || snare[1]) {
        static const float re[2][3] = {{.3035f, -.56546f, .10167f},
                                       {-.02773f, -.27390f, .03948f}};
        static const float im[2][3] = {{-.07009f, -.90204f, .02144f},
                                       {.14020f, -.06140f, .00593f}};
        n->dc = 0;
        for (unsigned i = 0; i < MP7_CLICK_MODES; ++i) {
            Mp7Click *c = &n->click[i];
            c->x = re[0][i]*snare[0] + re[1][i]*snare[1];
            c->y = im[0][i]*snare[0] + im[1][i]*snare[1];
            c->left = c->duration;
            n->dc -= c->x;
        }
    }
}

static void clicks(Mp7Noise *n, float *restrict output, size_t frames)
{
    for (unsigned k = 0; k < MP7_CLICK_MODES; ++k) {
        Mp7Click *c = &n->click[k];
        size_t count = frames < c->left ? frames : c->left;
        if (k == 0) {
            for (unsigned i = 0; i < count; ++i) {
                output[i] += n->dc;
                n->dc *= n->decay;
            }
        }
        for (unsigned i = 0; i < count; ++i) {
            float x = c->x;
            output[i] += x;
            c->x = x*c->c + c->y*c->s;
            c->y = c->y*c->c - x*c->s;
        }
        c->left -= count;
    }
}

void mp7_noise_render(Mp7Noise *n, float *restrict output, size_t frames)
{
    clicks(n, output, frames);
    while (frames) {
        unsigned count = frames > 64 ? 64 : (unsigned)frames;
        float diff[66];
        diff[0] = n->older;
        diff[1] = n->difference;
        uint32_t s = n->seed;
        for (unsigned i = 0; i < count; ++i) {
            /* One continuously running noise transistor feeds every gate.
             * Shape uniform noise for measured crest factor and unit RMS. */
            s ^= s << 13;
            s ^= s >> 17;
            s ^= s << 5;
            float x = (int32_t)s * 0x1p-31f;
            float xx = x*x;
            float xxxx = xx*xx;
            float y = x * (1.21257f + 2.12200f*xxxx*xxxx*xxxx);
            diff[i+2] = y - n->previous;
            n->previous = y;
        }
        n->seed = s;
        n->older = diff[count];
        n->difference = diff[count+1];

        for (unsigned v = 0; v < MP7_NOISE_COUNT; ++v) {
            Mp7Gate *g = &n->gates[v];
            unsigned i = 0;
            while (g->left && i < count) {
                unsigned span = g->left < count - i ? g->left : count - i;
                unsigned end = i + span;
                for (; i < end; ++i) {
                    float y = diff[i+2] + tilt[v]*diff[i+1] + curvature[v]*diff[i]
                            + g->a1*g->y + g->a2*g->prev;
                    g->prev = g->y;
                    g->y = y;
                    output[i] += y*g->gain;
                    g->gain += g->dg;
                    g->a1 += g->d1;
                    g->a2 += g->d2;
                }
                g->left -= span;
                if (!g->left) next(g, n->curve[v]);
            }
        }
        output += count;
        frames -= count;
    }
}
