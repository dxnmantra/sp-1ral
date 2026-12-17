/*
 * From ericlewis/sp1-midi @ 43f5eae, app/AppStateMachine.cpp
 * (MIT, Copyright (c) 2026 Eric Lewis). sp-1ral changes are marked "sp-1ral:";
 * provenance in apps/midi/README.md.
 *
 * SPDX-License-Identifier: MIT
 */
#include "AppStateMachine.hpp"

#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(app_hsm, LOG_LEVEL_INF);

// sp-1ral: removed upstream's per-tick core::watchdog::feed(), the Function-hold
// timer and the ShuttingDown (LED fade) / DeepSleep (sys_poweroff) states. The SDK
// kit feeds the WDT and owns power-off, so the app no longer races it at 3 s.

namespace app {
namespace {

constexpr int kPollCadenceMs = 20;

}  // namespace

// ── Idle: waiting for USB MIDI to become ready ──────────────────

static void idle_entry(void*) {
    LOG_INF("MIDI Controller: Idle (waiting for USB)");
}

static smf_state_result idle_run(void* o) {
    auto& m = smf::ctx<AppMachine>(o);

    if (m.midi != nullptr && m.midi->ready.load(std::memory_order_relaxed)) {
        smf::set_state(m.ctx, app_states[STATE_RUNNING]);
        return SMF_EVENT_HANDLED;
    }

    // Tick LED fades (e.g. boot animation)
    if (m.leds != nullptr) {
        m.leds->tick_fade();
    }

    k_sleep(K_MSEC(100));
    return SMF_EVENT_HANDLED;
}

// ── Running: poll faders + send MIDI ────────────────────────────

static void running_entry(void*) {
    LOG_INF("MIDI Controller: Running");
}

static smf_state_result running_run(void* o) {
    auto& m = smf::ctx<AppMachine>(o);

    // sp-1ral: upstream called m.midi->poll_faders() here, on main. The SAADC reads now
    // run on the system workqueue next to adc-keys (MidiController.cpp poll_faders()).
    if (m.fader_work != nullptr) {
        (void)k_work_submit(m.fader_work);
    }

    if (m.leds != nullptr) {
        m.leds->tick_fade();
    }

    // USB disconnected → back to idle
    if (m.midi != nullptr && !m.midi->ready.load(std::memory_order_relaxed)) {
        smf::set_state(m.ctx, app_states[STATE_IDLE]);
        return SMF_EVENT_HANDLED;
    }

    k_sleep(K_MSEC(kPollCadenceMs));
    return SMF_EVENT_HANDLED;
}

// ── State table ─────────────────────────────────────────────────

const smf_state app_states[STATE_COUNT] = {
    [STATE_IDLE] = smf::state(idle_entry, idle_run, nullptr),
    [STATE_RUNNING] = smf::state(running_entry, running_run, nullptr),
};

void run(AppMachine& m) {
    smf::set_initial(m.ctx, app_states[STATE_IDLE]);
    while (smf::run(m.ctx) == 0) {
    }
    LOG_ERR("App HSM terminated unexpectedly");
}

}  // namespace app
