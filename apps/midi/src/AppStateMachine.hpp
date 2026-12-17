/*
 * From ericlewis/sp1-midi @ 43f5eae, app/AppStateMachine.hpp
 * (MIT, Copyright (c) 2026 Eric Lewis). sp-1ral changes are marked "sp-1ral:";
 * provenance in apps/midi/README.md.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stem_player/Smf.hpp>
#include <zephyr/kernel.h>
#include <cstdint>

#include "Leds.hpp"
#include "MidiController.hpp"

namespace app {

// sp-1ral: STATE_SHUTTING_DOWN / STATE_DEEP_SLEEP removed. Power-off is the SDK
// safety kit's (Function 3 s -> sprl_poweroff()); the WDT is the kit's too.
enum AppState : uint8_t {
    STATE_IDLE,
    STATE_RUNNING,
    STATE_COUNT,
};

struct AppMachine {
    smf_ctx ctx;
    midi::MidiController* midi = nullptr;
    leds::Leds* leds = nullptr;
    // sp-1ral: Running submits this each tick; it runs midi->poll_faders() on the
    // system workqueue (main.cpp).
    struct k_work* fader_work = nullptr;
};

extern const smf_state app_states[STATE_COUNT];

void run(AppMachine& m);

}  // namespace app
