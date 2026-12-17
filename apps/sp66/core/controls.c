#include "controls.h"

enum { FADER_STEPS = 4096, FADER_HYSTERESIS = 42, POWER_SCANS = 180, VOLUME_STEPS = 16 };

static enum Tr66ControlKey press(Tr66KeyDebounce *key, enum Tr66ControlKey input)
{
    if (input != key->candidate) {
        key->candidate = input;
        key->consecutive = 0;
    }
    if (key->consecutive < 3 && ++key->consecutive == 3 && key->stable != input) {
        bool released = key->stable == TR66_KEY_NONE;
        key->stable = input;
        if (released)
            return input;
    }
    return TR66_KEY_NONE;
}

static unsigned slot(unsigned raw, unsigned slots, unsigned old, bool initialized)
{
    unsigned next = raw * slots / FADER_STEPS;
    if (initialized) {
        if (next > old && raw < ((old + 1) * FADER_STEPS) / slots + FADER_HYSTERESIS)
            return old;
        if (next < old && raw + FADER_HYSTERESIS >= (old * FADER_STEPS) / slots)
            return old;
    }
    return next < slots ? next : slots - 1;
}

static bool available(enum Tr66PatternId id)
{
    return id == TR66_OFF || tr66_patterns[id].ticks != 0;
}

void tr66_controls_init(Tr66Controls *controls)
{
    *controls = (Tr66Controls){.request.arrange = TR66_ARRANGE_AUTO,
                               .volume = VOLUME_STEPS - 1, .ds64_variation = 1};
}

static void roland(Tr66Controls *controls, Tr66Sequencer *seq, Tr66Input input,
                   enum Tr66ControlKey track, bool settled)
{
    tr66_balance(&seq->synth, 2.0f * input.fader[1] / (FADER_STEPS - 1) - 1.0f);
    controls->rhythm_slot = slot(input.fader[2], TR66_RHYTHM_COUNT + 1,
                                 controls->rhythm_slot, settled);
    controls->variation_slot = slot(input.fader[3], TR66_VARIATION_COUNT / 3,
                                    controls->variation_slot, settled);
    controls->request.rhythm = (enum Tr66PatternId)controls->rhythm_slot;

    if (track >= TR66_KEY_T1 && track <= TR66_KEY_T3)
        controls->bank = track - TR66_KEY_T1;
    if (track == TR66_KEY_T4) {
        if (input.fn) {
            if (controls->request.rhythm == TR66_OFF)
                controls->pinned_rhythms = 0;
            else if (available(controls->request.rhythm))
                controls->pinned_rhythms ^= TR66_RHYTHM_BIT(controls->request.rhythm);
            controls->fn_chord = true;
        } else {
            controls->variation_enabled = !controls->variation_enabled;
        }
    }

    controls->request.variation = TR66_OFF;
    if (controls->variation_enabled)
        controls->request.variation = TR66_ROCK_1 + 6 * controls->bank + controls->variation_slot;

    Tr66Selection playable = controls->request;
    bool rhythm_ready = available(playable.rhythm);
    bool variation_ready = available(playable.variation);
    controls->unavailable = !(rhythm_ready && variation_ready);
    if (!rhythm_ready)
        playable.rhythm = TR66_OFF;
    if (!variation_ready)
        playable.variation = TR66_OFF;
    tr66_seq_select_layers(seq, playable, controls->pinned_rhythms);
}

static void minipops(Tr66Controls *c, Tr66Sequencer *seq, Tr66Input input,
                     enum Tr66ControlKey track, bool settled)
{
    c->mp7_slot = slot(input.fader[2], 10, c->mp7_slot, settled);
    if (track == TR66_KEY_T4) {
        if (input.fn) {
            c->mp7_pins ^= 1u << c->mp7_slot;
            c->fn_chord = true;
        } else {
            c->mp7_bank ^= 1;
        }
    }
    if (track >= TR66_KEY_T1 && track <= TR66_KEY_T3)
        c->mp7_held ^= 1u << (track - TR66_KEY_T1);
    /* Tap Q, G or T to freeze that slider's level. The others follow F4. */
    for (unsigned i = 0; i < MP7_EXTRAS; ++i)
        if (!(c->mp7_held & (1u << i)))
            c->mp7_levels[i] = input.fader[3] / 4095.0f;
    mp7_levels(&seq->mini, input.fader[1] / 4095.0f, c->mp7_levels);
    uint32_t buttons = c->mp7_pins | (1u << c->mp7_slot);
    sp66_seq_minipops(seq, buttons << (10 * c->mp7_bank));
}

static void drumstar(Tr66Controls *c, Tr66Sequencer *seq, Tr66Input input,
                     enum Tr66ControlKey track, bool settled)
{
    c->ds64_slot = slot(input.fader[2], 8, c->ds64_slot, settled);
    c->ds64_row = slot(input.fader[3], 2, c->ds64_row, settled);
    if (track >= TR66_KEY_T1 && track <= TR66_KEY_T4)
        c->ds64_variation = track - TR66_KEY_T1;
    ds64_balance(&seq->star, input.fader[1] / 4095.0f);
    sp66_seq_drumstar(seq, 4 * (8 * c->ds64_row + c->ds64_slot) + c->ds64_variation);
}

bool tr66_controls_scan(Tr66Controls *c, Tr66Sequencer *seq, Tr66Input input)
{
    enum Tr66ControlKey track = press(&c->track, input.track);
    enum Tr66ControlKey side = press(&c->side, input.side);
    enum Engine engine = seq->next_engine;
    if (side == TR66_KEY_A || side == TR66_KEY_B) {
        if (!input.fn) {
            if (side == TR66_KEY_A && engine > ENGINE_TR66)
                --engine;
            if (side == TR66_KEY_B && engine < ENGINE_DS64)
                ++engine;
        } else {
            c->fn_chord = true;
            if (engine == ENGINE_TR66) {
                if (side == TR66_KEY_A && c->request.arrange > TR66_ARRANGE_A)
                    --c->request.arrange;
                if (side == TR66_KEY_B && c->request.arrange < TR66_ARRANGE_B)
                    ++c->request.arrange;
            }
        }
    }
    if (side == TR66_KEY_DOWN && c->volume > 0)
        --c->volume;
    if (side == TR66_KEY_UP && c->volume < VOLUME_STEPS - 1)
        ++c->volume;
    tr66_seq_tempo(seq, 50000 + 150000u * input.fader[0] / (FADER_STEPS - 1));

    const bool tap = !input.fn && !c->fn_chord && c->fn_scans >= 3 && c->fn_scans < POWER_SCANS;
    const bool settled = c->initialized && engine == seq->next_engine;
    if (engine == ENGINE_DS64) {
        drumstar(c, seq, input, track, settled);
        if (tap)
            tr66_seq_fill(seq);
    } else if (engine == ENGINE_MP7) {
        if (tap)
            c->mp7_pins = 0;
        minipops(c, seq, input, track, settled);
    } else {
        roland(c, seq, input, track, settled);
        if (tap)
            tr66_seq_fill(seq);
    }
    c->initialized = true;
    if (track == TR66_KEY_PLAY)
        tr66_seq_toggle_play(seq);

    if (input.fn)
        return ++c->fn_scans >= POWER_SCANS;
    c->fn_scans = 0;
    c->fn_chord = false;
    return false;
}

unsigned sp66_controls_leds(const Tr66Controls *controls, const Tr66Sequencer *seq, uint32_t now_ms)
{
    bool pending = seq->running && seq->next_engine != seq->engine;
    if (pending && now_ms % 250 < 125)
        return 0;
    if (seq->next_engine == ENGINE_DS64) {
        /* Bright = selected, dim = also heard on hardware, dark = inferred.
         * An inferred selection briefly goes dark once a second. */
        unsigned state = 0, first = seq->next_ds64_pattern & ~3u;
        for (unsigned v = 0; v < 4; ++v) {
            unsigned light = ds64_observed(first + v) ? 1u : 0u;
            if (v == controls->ds64_variation && (light || now_ms % 1000 < 875))
                light = 3;
            state |= light << (2 * v);
        }
        state |= 2u << (8 + controls->ds64_row * 2);
        if (seq->intro_armed || seq->fill_pending || (seq->running && !pending &&
                                                     (seq->intro || seq->fill)))
            state |= 3u << 12;
        if (seq->running && !pending && seq->tick % TR66_PPQN < 5)
            state |= (seq->tick == 0 ? 3u : 2u) << 14;
        return state;
    }
    if (seq->next_engine == ENGINE_MP7) {
        unsigned state = 0;
        for (unsigned i = 0; i < MP7_EXTRAS; ++i)
            state |= (controls->mp7_held & (1u << i) ? 3u : 1u) << (2 * i);
        if (controls->fn_scans ? (controls->mp7_pins & (1u << controls->mp7_slot)) :
                                controls->mp7_bank)
            state |= 3u << 6;
        if (seq->running && !pending) {
            unsigned beat = seq->tick / TR66_PPQN;
            state |= (seq->tick % TR66_PPQN < 4 ? 3u : 2u) << (8 + 2 * beat);
        }
        return state;
    }
    unsigned state = 3u << (controls->bank * 2);
    /* Show the pin for the rhythm under Fader 3 while Function is held. */
    bool t4_lit = controls->fn_scans > 0 ?
                  (controls->pinned_rhythms & TR66_RHYTHM_BIT(controls->request.rhythm)) != 0 :
                  controls->variation_enabled;
    if (t4_lit)
        state |= 3u << 6;
    if (controls->unavailable && (now_ms % 500 < 250))
        state &= ~(3u << (controls->bank * 2));

    unsigned bars = 0x0f;
    if (controls->request.arrange == TR66_ARRANGE_A)
        bars = 0x03;
    if (controls->request.arrange == TR66_ARRANGE_B)
        bars = 0x0c;
    for (unsigned i = 0; i < 4; ++i) {
        if (bars & (1u << i))
            state |= 1u << (8 + 2 * i);
    }
    if (seq->running && !pending) {
        unsigned bar = seq->bar;
        if (seq->selection.arrange == TR66_ARRANGE_A)
            bar %= 2;
        if (seq->selection.arrange == TR66_ARRANGE_B)
            bar = 2 + bar % 2;
        if (seq->fill)
            bar = 3;
        unsigned shift = 8 + 2 * bar;
        state &= ~(3u << shift);
        state |= (seq->tick < 4 ? 3u : 2u) << shift;
    }
    return state;
}
