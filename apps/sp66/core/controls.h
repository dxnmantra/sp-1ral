#ifndef TR66_CONTROLS_H
#define TR66_CONTROLS_H

#include "sequencer.h"

enum Tr66ControlKey {
    TR66_KEY_NONE, TR66_KEY_T1, TR66_KEY_T2, TR66_KEY_T3, TR66_KEY_T4,
    TR66_KEY_PLAY, TR66_KEY_A, TR66_KEY_B, TR66_KEY_DOWN, TR66_KEY_UP, TR66_KEY_INVALID,
};

typedef struct {
    enum Tr66ControlKey candidate, stable;
    unsigned consecutive;
} Tr66KeyDebounce;

typedef struct {
    uint16_t fader[4];       /* 0 through 4095, starting at the bottom */
    enum Tr66ControlKey track, side;
    bool fn;
} Tr66Input;

typedef struct {
    Tr66Selection request;
    uint16_t mp7_pins;      /* ten physical preset buttons, shared by both banks */
    uint8_t mp7_slot, mp7_bank, mp7_held;
    uint8_t ds64_slot, ds64_row, ds64_variation;
    float mp7_levels[MP7_EXTRAS];
    unsigned rhythm_slot, variation_slot, bank, volume;
    Tr66KeyDebounce track, side;
    uint16_t pinned_rhythms;
    unsigned fn_scans;
    bool variation_enabled, initialized, unavailable, fn_chord;
} Tr66Controls;

/* Four track and four side LEDs, two bits of brightness per LED. */
unsigned sp66_controls_leds(const Tr66Controls *controls, const Tr66Sequencer *seq, uint32_t now_ms);
void tr66_controls_init(Tr66Controls *controls);
/* Call on each 10 ms input scan. True requests shutdown. */
bool tr66_controls_scan(Tr66Controls *controls, Tr66Sequencer *seq, Tr66Input input);

#endif
