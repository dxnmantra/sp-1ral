#include "mp7.h"

#include <string.h>

const char *const mp7_voice_names[MP7_VOICE_COUNT] = {
    "kick", "conga", "large-bongo", "small-bongo", "clave", "rim", "cowbell",
    "quijada", "guiro", "guiro-short", "snare-1", "snare-2",
    "cymbal-1", "cymbal-2", "hi-hat", "tambourine",
};

static const float level[MP7_VOICE_COUNT] = {
    1.00f, .310f, .240f, .276f, .770f, 1.100f, .765f, 1.12f, 1.12f, 1.12f,
    .964f, .394f, .341f, .232f, .244f, .410f,
};

void mp7_levels(Mp7 *m, float balance, const float extra[MP7_EXTRAS])
{
    memcpy(m->gain, level, sizeof(level));
    m->gain[MP7_QUIJADA] *= extra[MP7_Q];
    m->gain[MP7_GUIRO] *= extra[MP7_G];
    m->gain[MP7_GUIRO_SHORT] *= extra[MP7_G];
    m->gain[MP7_TAMBOURINE] *= extra[MP7_T];
    for (unsigned v = MP7_CYMBAL; v <= MP7_MARACAS; ++v)
        m->gain[v] *= 2.0f * balance;
}

void mp7_init(Mp7 *m, float rate, uint32_t seed)
{
    mp7_tone_init(&m->tone, rate, seed);
    mp7_noise_init(&m->noise, rate, seed);
    memcpy(m->gain, level, sizeof(level));
}

void mp7_reset(Mp7 *m)
{
    mp7_tone_reset(&m->tone);
    mp7_noise_reset(&m->noise);
}

void mp7_hit(Mp7 *m, uint32_t voices)
{
    /* On the fourth beat the kick loses ~5% even with the quijada
     * fader down. In Mambo and Cha-Cha, with CO + CB, it loses ~11%. */
    const float kick = m->gain[MP7_KICK];
    if ((voices & MP7_BIT(MP7_KICK)) && (voices & MP7_BIT(MP7_QUIJADA))) {
        const uint32_t pair = MP7_BIT(MP7_CONGA) | MP7_BIT(MP7_COWBELL);
        m->gain[MP7_KICK] *= (voices & pair) == pair ? .89f : .95f;
    }
    mp7_tone_hit(&m->tone, voices, m->gain);
    m->gain[MP7_KICK] = kick;
    mp7_noise_hit(&m->noise, voices, m->gain);
}

void mp7_render(Mp7 *m, float *output, size_t frames)
{
    memset(output, 0, frames * sizeof(*output));
    mp7_tone_render(&m->tone, output, frames);
    mp7_noise_render(&m->noise, output, frames);
}
