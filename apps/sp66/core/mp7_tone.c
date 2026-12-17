#include "mp7_tone.h"

#include <math.h>
#include <string.h>

enum {
    QUI_ATTACK = MP7_QUIJADA, QUI_SECOND, QUI_RING, GUI_ATTACK, GUI_RING
};

/* A component is exp(-t/tau) * (a*cos(w*t) + b*sin(w*t)).
 * Short, often opposing components model the excitation and initial bend. */
typedef struct { float hz, tau_ms, a, b; } Mode;
static const Mode patches[MP7_TONE_PATCHES][MP7_RESONANCES] = {
    [MP7_KICK] = {
        { 63.11f, 36.9596f, -0.39573f, 0.79821f },
        { 31.91f, 13.0337f, -0.80419f, -0.31857f },
        { 58.92f, 17.0144f, 1.26811f, 0.54159f },
        { 86.11f, 2.2025f, -0.06786f, -0.89918f },
    },
    [MP7_CONGA] = {
        { 197.09f, 150.9264f, -0.10292f, -0.50296f },
        { 195.51f, 51.7413f, -0.91944f, 0.34942f },
        { 20.00f, 0.2254f, 1.02214f, 0.00127f },
    },
    [MP7_BONGO_LOW] = {
        { 424.54f, 18.0916f, -0.88107f, -0.34658f },
        { 416.24f, 5.9013f, -0.19227f, 0.36179f },
        { 306.17f, 0.1581f, 1.07325f, -1.30973f },
    },
    [MP7_BONGO_HIGH] = {
        { 630.83f, 9.2331f, -1.09837f, 0.03723f },
        { 579.42f, 2.7648f, 0.07589f, 0.17160f },
        { 565.80f, 0.1165f, 1.02247f, -2.58346f },
    },
    [MP7_CLAVE] = {
        { 2230.06f, 4.9065f, 0.09921f, -0.77449f },
        { 2204.75f, 1.8492f, -0.79517f, -0.07318f },
        { 1930.34f, 0.0559f, 0.69598f, 1.81818f },
    },
    [MP7_RIM] = {
        { 1564.42f, 0.8046f, -0.92415f, -0.77656f },
        { 1064.80f, 0.4068f, -0.00867f, 0.71170f },
        { 5924.63f, 0.0521f, 0.93283f, 0.37490f },
    },
    [MP7_COWBELL] = {
        { 837.42f, 37.0649f, 0.12162f, -0.09902f },
        { 832.03f, 11.8628f, -0.35182f, -0.06892f },
        { 4950.07f, 2.2891f, 0.30718f, -0.88787f },
        { 1851.21f, 0.0667f, -0.07695f, 1.65463f },
    },
    [QUI_ATTACK] = {
        { 2541.00f, 1.1096f, 0.11782f, 1.25151f },
        { 594.36f, 0.1165f, -0.62582f, -0.24443f },
        { 8100.00f, 0.0244f, 0.50799f, 0.00072f },
    },
    [QUI_SECOND] = {
        { 2841.48f, 0.6283f, 0.53785f, 1.09672f },
        { 2273.40f, 1.4166f, 0.11886f, -0.11137f },
        { 346.44f, 0.1990f, -0.65670f, 0.72387f },
    },
    [QUI_RING] = {
        { 2769.91f, 0.6364f, 0.73531f, 1.18514f },
        { 786.81f, 0.1362f, -0.91841f, 0.17973f },
        { 11470.87f, 0.0174f, 0.18311f, -0.29979f },
    },
    [GUI_ATTACK] = {
        { 4101.02f, 0.2344f, -1.81007f, -0.52620f },
        { 1856.77f, 0.0949f, 0.68356f, -0.29593f },
        { 12500.00f, 0.0253f, 1.12651f, 1.74330f },
    },
    [GUI_RING] = {
        { 4122.28f, 0.2350f, -1.63811f, -0.07835f },
        { 1599.41f, 0.0939f, 0.41452f, -0.40302f },
        { 12500.00f, 0.0237f, 1.22358f, 0.34609f },
    },
};

void mp7_tone_init(Mp7Tone *tone, float rate, uint32_t seed)
{
    (void)seed;
    memset(tone, 0, sizeof(*tone));
    tone->frames_per_ms = rate * 0.001f;
    tone->ripple_step = (uint32_t)(4294967296.0f / (10.0f * tone->frames_per_ms));
    tone->jaw_step = (uint32_t)(4294967296.0f / (36.36f * tone->frames_per_ms));
    tone->jaw_phase = UINT32_C(2176300000);
    tone->ripple_phase = UINT32_C(980400000);
    for (unsigned v = 0; v < MP7_TONE_PATCHES; ++v) {
        for (unsigned i = 0; i < MP7_RESONANCES; ++i) {
            const Mode *p = &patches[v][i];
            Mp7Mode *m = &tone->modes[v][i];
            if (p->tau_ms == 0.0f) break;
            float phase = 6.283185307f * p->hz / rate;
            float tau = p->tau_ms * tone->frames_per_ms;
            float r = expf(-1.0f / tau);
            m->c = r * cosf(phase);
            m->s = r * sinf(phase);
            m->duration = (unsigned)(10.0f * tau + 1.0f);
        }
    }
}

void mp7_tone_reset(Mp7Tone *tone)
{
    for (unsigned v = 0; v < MP7_TONE_PATCHES; ++v)
        for (unsigned i = 0; i < MP7_RESONANCES; ++i)
            tone->modes[v][i].left = 0;
    tone->jaw.left = tone->scrape.left = 0;
    tone->jaw_phase = UINT32_C(2176300000);
    tone->ripple_phase = UINT32_C(980400000);
}

/* When the conga is struck again its decay and pitch sweep start over.
 * Project the tank's remaining displacement and quadrature onto the
 * attack modes. The fast mode absorbs any instantaneous level change. */
static void restrike_conga(Mp7Mode *m, float gain)
{
    float x = m[0].x + (m[1].left ? m[1].x : 0.0f);
    float y = m[0].y + (m[1].left ? m[1].y : 0.0f);
    float in_phase = -1.32f * x + 0.73f * y;
    float quadrature = -0.50f * y;
    /* Bound regeneration even on rapid or simultaneous triggers. */
    float bound = 0.50f * fabsf(gain);
    if (in_phase > bound) in_phase = bound;
    if (in_phase < -bound) in_phase = -bound;
    if (quadrature > bound) quadrature = bound;
    if (quadrature < -bound) quadrature = -bound;
    for (unsigned i = 0; i < 2; ++i) {
        const Mode *p = &patches[MP7_CONGA][i];
        m[i].x = p->a * in_phase - p->b * quadrature;
        m[i].y = p->b * in_phase + p->a * quadrature;
        m[i].left = m[i].duration;
    }
    if (!m[2].left) m[2].x = m[2].y = 0.0f;
    m[2].x += x - m[0].x - m[1].x;
    m[2].left = m[2].duration;
}

static void strike(Mp7Tone *tone, unsigned patch, float gain)
{
    if (patch == MP7_CONGA && tone->modes[patch][0].left)
        restrike_conga(tone->modes[patch], gain);

    for (unsigned i = 0; i < MP7_RESONANCES; ++i) {
        Mp7Mode *m = &tone->modes[patch][i];
        if (!m->duration) break;
        /* A second trigger excites a still-ringing tank. */
        if (!m->left) m->x = m->y = 0.0f;
        m->x += patches[patch][i].a * gain;
        m->y += patches[patch][i].b * gain;
        m->left = m->duration;
    }
}

static void schedule(Mp7Tone *tone, Mp7Pulse *pulse, float ms)
{
    float frames = pulse->fraction + ms * tone->frames_per_ms;
    pulse->wait = (unsigned)(frames + 0.5f);
    pulse->fraction = frames - (float)pulse->wait;
}

void mp7_tone_hit(Mp7Tone *tone, uint32_t mask, const float *gains)
{
    for (unsigned v = 0; v < MP7_QUIJADA; ++v)
        if ((mask & MP7_BIT(v)) && gains[v] != 0.0f)
            strike(tone, v, gains[v]);

    if (mask & MP7_BIT(MP7_QUIJADA)) {
        tone->jaw = (Mp7Pulse){ .gain = gains[MP7_QUIJADA],
            .left = gains[MP7_QUIJADA] == 0.0f ? 0u : 56u,
            .fast = 0.3831f, .slow = 0.0849f };
        /* First strike follows the trigger. The rest land on a free-running
         * 27.5 Hz clock, so the first gap changes from hit to hit. */
        tone->jaw_gap = 36.36f * (1.0f - (float)tone->jaw_phase / 4294967296.0f);
        if (tone->jaw_gap < 1.0f) tone->jaw_gap += 36.36f;
        schedule(tone, &tone->jaw, 1.134f);
    }

    /* Gate release stops new pulses, letting the last tooth finish. */
    if (mask & MP7_GUIRO_OFF) tone->scrape.left = 0;
    if (mask & (MP7_BIT(MP7_GUIRO) | MP7_BIT(MP7_GUIRO_SHORT))) {
        unsigned v = mask & MP7_BIT(MP7_GUIRO) ? MP7_GUIRO : MP7_GUIRO_SHORT;
        tone->short_stroke = v == MP7_GUIRO_SHORT;
        unsigned teeth = tone->short_stroke ? 20u : 77u;
        if (mask & MP7_GUIRO_HOLD) teeth = UINT32_MAX;
        tone->scrape = (Mp7Pulse){ .gain = gains[v],
            .left = gains[v] == 0.0f ? 0u : teeth,
            .bend = tone->short_stroke ? 0.256f : 0.229f };
    }
}

static void jaw_pulse(Mp7Tone *tone)
{
    Mp7Pulse *q = &tone->jaw;
    unsigned i = q->index++;
    --q->left;
    float gap = tone->jaw_gap;
    if (i == 0) {
        strike(tone, QUI_ATTACK, q->gain * 0.482f);
        schedule(tone, q, gap);
    } else if (i == 1) {
        /* The tank reaches full amplitude roughly 21 ms after triggering. */
        float level = gap < 21.0f ? 0.55f + 0.0214f * gap : 1.0f;
        strike(tone, QUI_SECOND, q->gain * level);
        schedule(tone, q, 36.417f);
    } else if (i == 3 || i == 5) {
        /* Faint second edges of the two strongest oscillator pulses. */
        strike(tone, QUI_RING, q->gain * (i == 3 ? -0.18f : -0.072f));
        schedule(tone, q, 9.05f);
    } else {
        float level = i == 2 ? 1.0f :
                      i == 4 ? 0.897f - 0.0112f * gap :
                      (q->fast + q->slow) * (1.153f - 0.0085f * gap);
        strike(tone, QUI_RING, q->gain * level);
        float period = 36.44f;
        if (i >= 4) period -= 0.020f * (float)(i < 12 ? i - 3 : 9);
        schedule(tone, q, i < 6 ? period - 9.05f : period);
        if (i >= 6) {
            q->fast *= 0.6409f;
            q->slow *= 0.8717f;
        }
    }
}

/* The tooth times in the Korg capture show 100 Hz modulation of about
 * +/-25 us. Even that small amount roughens a train of 4 kHz clicks. */
static float scrape_ripple(uint32_t phase)
{
    float x = (float)phase / 4294967296.0f;
    return -0.1098f * (x < 0.456f ? x : 0.837f * (1.0f - x));
}

static void scrape_pulse(Mp7Tone *tone)
{
    Mp7Pulse *g = &tone->scrape;
    unsigned i = g->index;
    if (i < 60u) ++g->index;
    if (g->left != UINT32_MAX) --g->left;
    strike(tone, i ? GUI_RING : GUI_ATTACK, g->gain * (i ? 0.587f : 0.936f));
    /* The first interval stretches. Subsequent intervals drift as the
     * relaxation oscillator settles. Bound the extrapolation on held gates. */
    float n = (float)i;
    float period = tone->short_stroke ? 13.1458f :
                   13.00114f + n * (0.00349f - n * 0.0002561f);
    period += g->bend;
    uint32_t phase = tone->ripple_phase;
    uint32_t delta = (uint32_t)((period - 10.0f) * 429496729.6f);
    schedule(tone, g, period + scrape_ripple(phase + delta) - scrape_ripple(phase));
    g->bend *= 0.09f;
}

static void ring(Mp7Mode *m, float *output, size_t frames)
{
    float x = m->x, y = m->y, c = m->c, s = m->s;
    if (frames > m->left) frames = m->left;
    for (size_t j = 0; j < frames; ++j) {
        output[j] += x;
        float next = c*x + s*y;
        y = c*y - s*x;
        x = next;
    }
    m->left -= frames;
    m->x = x;
    m->y = y;
}

void mp7_tone_render(Mp7Tone *tone, float *output, size_t frames)
{
    tone->jaw_phase += (uint32_t)frames * tone->jaw_step;
    while (frames) {
        Mp7Pulse *q = &tone->jaw, *g = &tone->scrape;
        if (q->left && !q->wait) jaw_pulse(tone);
        if (g->left && !g->wait) scrape_pulse(tone);
        size_t n = frames;
        if (q->left && n > q->wait) n = q->wait;
        if (g->left && n > g->wait) n = g->wait;
        for (unsigned v = 0; v < MP7_TONE_PATCHES; ++v) {
            for (unsigned i = 0; i < MP7_RESONANCES; ++i) {
                Mp7Mode *m = &tone->modes[v][i];
                if (m->left) ring(m, output, n);
            }
        }
        if (q->left) q->wait -= n;
        if (g->left) g->wait -= n;
        tone->ripple_phase += (uint32_t)n * tone->ripple_step;
        output += n;
        frames -= n;
    }
}
