#include <string.h>

#include "sequencer.h"

static unsigned score_bar(const Tr66Sequencer *seq)
{
    if (seq->fill)
        return 3;
    switch (seq->selection.arrange) {
    case TR66_ARRANGE_A: return seq->bar % 2;
    case TR66_ARRANGE_B: return 2 + seq->bar % 2;
    case TR66_ARRANGE_AUTO: return seq->bar;
    }
    return 0;
}

static Tr66TriggerMask pattern_voices(const Tr66Sequencer *seq, Tr66Layer *layer, unsigned bar)
{
    enum { TRIPLE_HALF = 3 * TR66_PPQN / 2, COMMON_HALF = 2 * TR66_PPQN };
    const Tr66Pattern *pattern = &tr66_patterns[layer->pattern];
    const Tr66Bar *part = &pattern->bars[bar];
    unsigned tick = seq->tick;
    /* The 3/4 shunt skips counter positions 6 and 7 of each half-bar.
     * In triple time the second half of a 4/4 score starts at count 8. */
    if (seq->bar_ticks == 2 * TRIPLE_HALF && pattern->ticks == 2 * COMMON_HALF &&
        tick >= TRIPLE_HALF)
        tick += COMMON_HALF - TRIPLE_HALF;

    while (layer->event_index < part->count && part->events[layer->event_index].tick < tick)
        ++layer->event_index;
    Tr66TriggerMask voices = 0;
    if (layer->event_index < part->count && part->events[layer->event_index].tick == tick)
        voices = part->events[layer->event_index++].voices;
    /* The pickup is on the first pulse of the selected cycle. */
    if (seq->tick == 0) {
        if (bar == 0 && seq->selection.arrange == TR66_ARRANGE_AUTO)
            voices |= pattern->auto_pickup;
        if (bar == 2 && seq->selection.arrange == TR66_ARRANGE_B)
            voices |= pattern->b_pickup;
    }
    return voices;
}

static Tr66TriggerMask tr66_tick(Tr66Sequencer *seq)
{
    const unsigned bar = score_bar(seq);
    /* A coincident trigger fires each voice circuit once. */
    Tr66TriggerMask mask = 0;
    for (unsigned i = 0; i < seq->layer_count; ++i)
        mask |= pattern_voices(seq, &seq->layers[i], bar);
    /* The RS input excites the same resonator in either shunt position. */
    const Tr66TriggerMask shared_rs = (1u << TR66_RIM) | (1u << TR66_COWBELL);
    if (mask & shared_rs)
        mask = (mask & ~shared_rs) | (1u << (seq->rim_selected ? TR66_RIM : TR66_COWBELL));
    if (mask != 0)
        tr66_hit(&seq->synth, mask);
    return mask;
}

static void play_tick(Tr66Sequencer *seq)
{
    uint32_t mask;
    if (seq->engine == ENGINE_DS64) {
        if (seq->intro)
            mask = ds64_intro(seq->ds64_pattern, seq->tick);
        else if (seq->fill)
            mask = ds64_fill(seq->ds64_pattern, seq->bar, seq->tick);
        else
            mask = ds64_events(seq->ds64_pattern, seq->bar, seq->tick);
        if (mask)
            ds64_hit(&seq->star, mask);
    } else if (seq->engine == ENGINE_MP7) {
        mask = mp7_layer_events(seq->mp7_patterns, seq->bar, seq->tick);
        if (mask != 0)
            mp7_hit(&seq->mini, mask);
    } else {
        mask = tr66_tick(seq);
    }
    if (mask && seq->listener)
        seq->listener(seq->listener_context, seq->frame, mask);
}

static void add_layer(Tr66Sequencer *seq, enum Tr66PatternId pattern)
{
    seq->layers[seq->layer_count++] = (Tr66Layer){.pattern = pattern};
    /* Any triple-time selector grounds the shared 3/4 shunt. */
    if (tr66_patterns[pattern].ticks < seq->bar_ticks)
        seq->bar_ticks = tr66_patterns[pattern].ticks;
}

enum { SWITCH_FRAMES = 96 };

static void prepare_bar(Tr66Sequencer *seq)
{
    seq->tick = 0;
    seq->intro = false;
    if (seq->engine != seq->next_engine) {
        seq->engine = seq->next_engine;
        seq->bar = 0;
        /* Start the new instrument with clean resonators. Bring the old
         * output to zero over 2 ms without running both engines at once. */
        seq->switch_tail = seq->last_sample;
        seq->side_tail = seq->last_side;
        seq->switch_frames = SWITCH_FRAMES;
        if (seq->engine == ENGINE_DS64)
            ds64_reset(&seq->star);
        else if (seq->engine == ENGINE_MP7)
            mp7_reset(&seq->mini);
        else
            tr66_reset(&seq->synth);
    }
    if (seq->engine == ENGINE_MP7) {
        seq->fill = seq->fill_pending = false;
        if (seq->mp7_patterns != seq->next_mp7_patterns)
            mp7_hit(&seq->mini, MP7_GUIRO_OFF);
        seq->mp7_patterns = seq->next_mp7_patterns;
        seq->bar_ticks = mp7_layer_ticks(seq->mp7_patterns);
        return;
    }
    seq->fill = seq->fill_pending;
    seq->fill_pending = false;
    if (seq->engine == ENGINE_DS64) {
        seq->ds64_pattern = seq->next_ds64_pattern;
        seq->bar_ticks = ds64_ticks(seq->ds64_pattern);
        return;
    }
    seq->selection = seq->next_selection;
    seq->layer_count = 0;
    seq->bar_ticks = 4 * TR66_PPQN;
    /* Cowbell is the default RS tuning. The Bossa Nova button selects rim. */
    seq->rim_selected = (seq->next_rhythms & TR66_RHYTHM_BIT(TR66_BOSSA_NOVA)) != 0;
    for (unsigned rhythm = TR66_WALTZ; rhythm <= TR66_RHYTHM_COUNT; ++rhythm)
        if (seq->next_rhythms & TR66_RHYTHM_BIT(rhythm))
            add_layer(seq, (enum Tr66PatternId)rhythm);
    if (seq->selection.variation != TR66_OFF)
        add_layer(seq, seq->selection.variation);
}

static void advance_tick(Tr66Sequencer *seq)
{
    if (++seq->tick == seq->bar_ticks) {
        seq->bar = seq->intro ? 0 : (seq->bar + 1) % TR66_SCORE_BARS;
        prepare_bar(seq);
    }
    play_tick(seq);
}

void tr66_seq_init(Tr66Sequencer *seq, unsigned rate, uint32_t seed)
{
    *seq = (Tr66Sequencer){0};
    tr66_init(&seq->synth, (float)rate, seed);
    mp7_init(&seq->mini, (float)rate, seed);
    ds64_init(&seq->star, (float)rate, seed);
    seq->period = (uint64_t)rate * 60000;
    tr66_seq_tempo(seq, 120000);
}

static void queue_engine(Tr66Sequencer *seq, enum Engine engine)
{
    if (engine != seq->next_engine) {
        seq->intro_armed = seq->fill_pending = false;
        seq->next_engine = engine;
    }
}

bool tr66_seq_select(Tr66Sequencer *seq, Tr66Selection selection)
{
    return tr66_seq_select_layers(seq, selection, 0);
}

bool tr66_seq_select_layers(Tr66Sequencer *seq, Tr66Selection selection, uint16_t additional_rhythms)
{
    if ((unsigned)selection.rhythm > TR66_RHYTHM_COUNT ||
        (unsigned)selection.variation > TR66_PATTERN_COUNT ||
        (selection.variation != TR66_OFF && (unsigned)selection.variation <= TR66_RHYTHM_COUNT) ||
        (unsigned)selection.arrange > TR66_ARRANGE_B ||
        (additional_rhythms & ~TR66_RHYTHM_MASK) != 0)
        return false;
    if (selection.variation != TR66_OFF && tr66_patterns[selection.variation].ticks == 0)
        return false;
    uint16_t rhythms = additional_rhythms;
    if (selection.rhythm != TR66_OFF)
        rhythms |= TR66_RHYTHM_BIT(selection.rhythm);
    for (unsigned rhythm = TR66_WALTZ; rhythm <= TR66_RHYTHM_COUNT; ++rhythm)
        if ((rhythms & TR66_RHYTHM_BIT(rhythm)) && tr66_patterns[rhythm].ticks == 0)
            return false;
    queue_engine(seq, ENGINE_TR66);
    seq->next_selection = selection;
    seq->next_rhythms = rhythms;
    return true;
}

bool sp66_seq_minipops(Tr66Sequencer *seq, uint32_t patterns)
{
    if (!patterns || (patterns >> MP7_PATTERN_COUNT))
        return false;
    queue_engine(seq, ENGINE_MP7);
    seq->next_mp7_patterns = patterns;
    return true;
}

bool sp66_seq_drumstar(Tr66Sequencer *seq, unsigned pattern)
{
    if (pattern >= DS64_PATTERN_COUNT)
        return false;
    queue_engine(seq, ENGINE_DS64);
    seq->next_ds64_pattern = pattern;
    return true;
}

void tr66_seq_tempo(Tr66Sequencer *seq, unsigned bpm_milli)
{
    if (bpm_milli < 50000)
        bpm_milli = 50000;
    if (bpm_milli > 200000)
        bpm_milli = 200000;
    seq->increment = bpm_milli * TR66_PPQN;
}

static void start_at(Tr66Sequencer *seq, unsigned tick)
{
    seq->running = true;
    seq->phase = 0;
    seq->frame = 0;
    seq->fill_pending = false;
    prepare_bar(seq);
    seq->bar = (tick / seq->bar_ticks) % TR66_SCORE_BARS;
    seq->tick = tick % seq->bar_ticks;
    seq->intro = seq->engine == ENGINE_DS64 && seq->intro_armed && tick == 0;
    seq->intro_armed = false;
    play_tick(seq);
}

void tr66_seq_start(Tr66Sequencer *seq)
{
    seq->midi_follow = false;
    seq->midi_armed = false;
    seq->midi_seek = false;
    start_at(seq, 0);
}

void tr66_seq_stop(Tr66Sequencer *seq)
{
    if (seq->engine == ENGINE_MP7)
        mp7_hit(&seq->mini, MP7_GUIRO_OFF);
    seq->running = false;
    seq->fill_pending = false;
    seq->midi_armed = false;
}

static void midi_arm(Tr66Sequencer *seq)
{
    tr66_seq_stop(seq);
    seq->midi_follow = true;
    seq->midi_armed = true;
}

void tr66_seq_toggle_play(Tr66Sequencer *seq)
{
    if (seq->running || seq->midi_armed) {
        tr66_seq_stop(seq);
    } else if (seq->midi_clock_seen) {
        /* Allow a clock source that sends pulses without transport. */
        seq->midi_seek = true;
        seq->midi_position = 0;
        midi_arm(seq);
    } else {
        tr66_seq_start(seq);
    }
}

void tr66_seq_midi_disconnect(Tr66Sequencer *seq)
{
    if (seq->midi_follow)
        tr66_seq_stop(seq);
    seq->midi_follow = false;
    seq->midi_clock_seen = false;
    seq->midi_seek = false;
}

void tr66_seq_midi_poll(Tr66Sequencer *seq, uint32_t now_ms)
{
    /* Unsigned subtraction keeps this valid across uptime wraparound. */
    if ((seq->midi_armed || seq->midi_clock_seen) &&
        now_ms - seq->midi_activity_ms >= 500) {
        seq->midi_clock_seen = false;
        if (seq->midi_follow)
            tr66_seq_stop(seq);
    }
}

void tr66_seq_midi_event(Tr66Sequencer *seq, Tr66MidiEvent event, uint32_t now_ms)
{
    _Static_assert(TR66_PPQN == 24, "The score uses one tick per MIDI clock");
    tr66_seq_midi_poll(seq, now_ms);
    switch (event.status) {
    case TR66_MIDI_CLOCK:
        seq->midi_activity_ms = now_ms;
        seq->midi_clock_seen = true;
        if (!seq->midi_follow || (!seq->running && !seq->midi_armed))
            break;
        seq->running = true;
        seq->midi_armed = false;
        if (seq->midi_seek) {
            seq->midi_seek = false;
            start_at(seq, seq->midi_position * (TR66_PPQN / 4));
        } else {
            advance_tick(seq);
        }
        break;
    case TR66_MIDI_START:
        seq->midi_seek = true;
        seq->midi_position = 0;
        seq->midi_activity_ms = now_ms;
        midi_arm(seq);
        break;
    case TR66_MIDI_CONTINUE:
        if (seq->midi_follow && (seq->running || seq->midi_armed))
            break;
        /* A new instrument or an armed intro starts at the top unless
         * the host supplied an explicit song position. */
        if (!seq->midi_seek &&
            (!seq->midi_follow || seq->engine != seq->next_engine || seq->intro_armed)) {
            seq->midi_seek = true;
            seq->midi_position = 0;
        }
        seq->midi_activity_ms = now_ms;
        midi_arm(seq);
        break;
    case TR66_MIDI_STOP:
        if (seq->midi_follow) {
            tr66_seq_stop(seq);
            seq->midi_activity_ms = now_ms;
        }
        break;
    case TR66_MIDI_POSITION:
        if (!seq->midi_follow || (!seq->running && !seq->midi_armed)) {
            seq->midi_position = event.position;
            seq->midi_seek = true;
        }
        break;
    }
}

void tr66_seq_fill(Tr66Sequencer *seq)
{
    if (seq->running)
        seq->fill_pending = true;
    else if (seq->next_engine == ENGINE_DS64)
        seq->intro_armed = !seq->intro_armed;
}

static void render_active(Tr66Sequencer *seq, float *output, float *side, size_t frames)
{
    if (!frames)
        return;
    if (seq->engine == ENGINE_DS64) {
        ds64_render(&seq->star, output, side, frames);
        /* Match the other machines' output level before the master gain. */
        for (size_t i = 0; i < frames; ++i) {
            output[i] *= 2.5f;
            if (side)
                side[i] *= 2.5f;
        }
    } else if (seq->engine == ENGINE_MP7)
        mp7_render(&seq->mini, output, frames);
    else
        tr66_render(&seq->synth, output, frames);
    if (side && seq->engine != ENGINE_DS64)
        memset(side, 0, frames * sizeof(*side));
    for (size_t i = 0; seq->switch_frames && i < frames; ++i) {
        float g = (float)seq->switch_frames / SWITCH_FRAMES;
        output[i] += seq->switch_tail * g;
        if (side)
            side[i] += seq->side_tail * g;
        --seq->switch_frames;
    }
    seq->last_sample = output[frames - 1];
    seq->last_side = side ? side[frames - 1] : 0.f;
}

void sp66_seq_render(Tr66Sequencer *seq, float *output, float *side, size_t frames)
{
    if (!seq->running) {
        render_active(seq, output, side, frames);
        return;
    }
    if (seq->midi_follow) {
        render_active(seq, output, side, frames);
        seq->frame += frames;
        return;
    }
    while (frames > 0) {
        if (seq->phase >= seq->period) {
            seq->phase -= seq->period;
            advance_tick(seq);
        }
        const uint64_t distance = seq->period - seq->phase;
        size_t span = (size_t)((distance + seq->increment - 1) / seq->increment);
        if (span > frames)
            span = frames;
        render_active(seq, output, side, span);
        seq->phase += (uint64_t)span * seq->increment;
        seq->frame += span;
        output += span;
        if (side)
            side += span;
        frames -= span;
    }
}

void tr66_seq_render(Tr66Sequencer *seq, float *output, size_t frames)
{
    sp66_seq_render(seq, output, NULL, frames);
}
