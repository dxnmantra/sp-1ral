/*
 * From ericlewis/sp1-midi @ 43f5eae, app/MidiController.cpp
 * (MIT, Copyright (c) 2026 Eric Lewis). sp-1ral changes are marked "sp-1ral:";
 * provenance in apps/midi/README.md.
 *
 * SPDX-License-Identifier: MIT
 */
#include "MidiController.hpp"
#include "Leds.hpp"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <algorithm>
#include <cmath>

LOG_MODULE_REGISTER(midi_ctrl, LOG_LEVEL_INF);

namespace midi {

// sp-1ral: Zephyr's UMP_MIDI1_CHANNEL_VOICE() is a C compound literal whose int expression
// narrows to uint32_t in C++ (-Wnarrowing). Same word, built unsigned.
static struct midi_ump midi1_voice(uint8_t command, uint8_t p1, uint8_t p2) {
    struct midi_ump ump = {};
    ump.data[0] = (uint32_t{UMP_MT_MIDI1_CHANNEL_VOICE} << 28) |
                  (uint32_t{kMidiGroup & 0x0fu} << 24) | (uint32_t{command & 0x0fu} << 20) |
                  (uint32_t{kMidiChannel & 0x0fu} << 16) | (uint32_t{p1 & 0x7fu} << 8) |
                  uint32_t{p2 & 0x7fu};
    return ump;
}

// sp-1ral: usbd_midi_send() fills an unlocked ring buffer (zephyr/subsys/usb/device_next/
// class/usbd_midi2.c:483-492). Its producers here are the system workqueue (keys, faders),
// the usbd thread (UMP stream replies) and the kit's end thread (All Notes Off), so every
// send goes through one mutex. Nothing blocks while it is held.
K_MUTEX_DEFINE(send_lock);

int send_ump(const struct device* dev, const struct midi_ump ump) {
    k_mutex_lock(&send_lock, K_FOREVER);
    const int ret = usbd_midi_send(dev, ump);
    k_mutex_unlock(&send_lock);
    return ret;
}

void MidiController::send_cc(uint8_t cc, uint8_t value) {
    if (!ready.load(std::memory_order_relaxed) || midi_dev == nullptr) {
        return;
    }
    send_ump(midi_dev, midi1_voice(UMP_MIDI_CONTROL_CHANGE, cc, value));
}

void MidiController::send_note(uint8_t note, bool on, uint8_t velocity) {
    if (!ready.load(std::memory_order_relaxed) || midi_dev == nullptr) {
        return;
    }
    const uint8_t cmd = on ? UMP_MIDI_NOTE_ON : UMP_MIDI_NOTE_OFF;
    send_ump(midi_dev, midi1_voice(cmd, note, on ? velocity : 0));
}

void MidiController::send_mmc(uint8_t command) {
    if (!ready.load(std::memory_order_relaxed) || midi_dev == nullptr) {
        return;
    }

    // MMC SysEx: F0 7F 7F 06 <cmd> F7
    // In UMP MT=3 (Data Message 64-bit):
    //   Word 0: [MT=3][Group][Status=0(complete)][NumBytes=4][0x7F][0x7F]
    //   Word 1: [0x06][cmd][0x00][0x00]
    const struct midi_ump ump = {.data = {
        (UMP_MT_DATA_64 << 28)
        | (static_cast<uint32_t>(kMidiGroup) << 24)
        | (0x0U << 20)           // status = complete SysEx
        | (0x4U << 16)           // 4 payload bytes
        | (0x7FU << 8)           // byte 0: universal real-time
        | 0x7FU,                 // byte 1: all devices
        (0x06U << 24)            // byte 2: MMC command
        | (static_cast<uint32_t>(command) << 16) // byte 3: sub-command
    }};
    send_ump(midi_dev, ump);
}

// sp-1ral: runs only on the system workqueue (main.cpp fader_work), the thread that also
// runs the adc-keys drivers, so the SAADC never has two users at once. Channel setup is
// here too: adc_channel_setup() takes no ADC lock (adc_nrfx_saadc.c:220-291) and
// nrfx_saadc_channel_config() returns -EBUSY mid-conversion (nrfx_saadc.c:465-471), which
// upstream's unchecked setup in main could hit while adc-keys was sampling.
void MidiController::poll_faders() {
    if (!faders_set_up_) {
        faders_set_up_ = true;
        for (int i = 0; i < kNumFaders; ++i) {
            const int ret = adc_is_ready_dt(&fader_adc[i])
                ? adc_channel_setup_dt(&fader_adc[i]) : -ENODEV;
            if (ret < 0) {
                LOG_ERR("Fader %d ADC setup failed: %d", i, ret);
            } else {
                fader_ok_ |= BIT(i);
            }
        }
    }
    for (int i = 0; i < kNumFaders; ++i) {
        if (!(fader_ok_ & BIT(i))) {
            continue;
        }
        int16_t sample = 0;
        struct adc_sequence seq = {};
        (void)adc_sequence_init_dt(&fader_adc[i], &seq);
        seq.buffer = &sample;
        seq.buffer_size = sizeof(sample);

        const int ret = adc_read_dt(&fader_adc[i], &seq);
        if (ret < 0) {
            if (poll_count_ < 3) {
                LOG_WRN("Fader %d ADC read failed: %d", i, ret);
            }
            continue;
        }

        sample = static_cast<int16_t>(std::clamp<int>(sample, 0, 0x0FF0));

        if (poll_count_ < 3) {
            LOG_INF("Fader %d: raw=%d cc=%d", i, sample, sample >> 5);
        }

        if (std::abs(sample - last_fader_raw[i]) < kFaderDeadband) {
            continue;
        }

        last_fader_raw[i] = sample;

        const uint8_t cc_val = static_cast<uint8_t>(
            std::clamp<int>(sample >> 5, 0, 127));

        if (cc_val != last_fader_cc[i]) {
            last_fader_cc[i] = cc_val;
            send_cc(kCcFader1 + static_cast<uint8_t>(i), cc_val);
        }
    }
    ++poll_count_;
}

void MidiController::set_track_led(int index, uint8_t brightness) {
    if (track_led_pwm == nullptr || index < 0 || index >= kNumTrackLeds) {
        return;
    }
    const struct pwm_dt_spec* spec = &track_led_pwm[index];
    const uint32_t pulse = (spec->period * brightness) / 127U;
    leds::pwm_set(spec, pulse);
}

void MidiController::on_rx(const struct midi_ump& ump) {
    if (UMP_MT(ump) != UMP_MT_MIDI1_CHANNEL_VOICE) {
        return;
    }

    const uint8_t cmd = UMP_MIDI_COMMAND(ump);
    const uint8_t note = UMP_MIDI1_P1(ump);
    const uint8_t vel = UMP_MIDI1_P2(ump);

    if (note >= kNoteTrack1 && note < kNoteTrack1 + kNumTrackLeds) {
        const int led = note - kNoteTrack1;
        if (cmd == UMP_MIDI_NOTE_ON) {
            set_track_led(led, vel);
        } else if (cmd == UMP_MIDI_NOTE_OFF) {
            set_track_led(led, 0);
        }
    }
}

}  // namespace midi
