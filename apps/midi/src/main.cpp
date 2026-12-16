/*
 * From ericlewis/sp1-midi @ 43f5eae, app/main.cpp
 * (MIT, Copyright (c) 2026 Eric Lewis). sp-1ral changes are marked "sp-1ral:";
 * provenance in apps/midi/README.md.
 *
 * SPDX-License-Identifier: MIT
 */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/class/usbd_midi2.h>
#include <zephyr/usb/bos.h>
#include <zephyr/shell/shell.h>
#include <cmsis_core.h>
#include <string.h>

extern "C" {
#include <ump_stream_responder.h>
}

#include "AppStateMachine.hpp"
#include "Leds.hpp"
#include "MidiController.hpp"
#include "PowerManager.hpp"
// sp-1ral: SDK headers have no extern "C" guard yet.
extern "C" {
#include <sprl/sprl.h>
}

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

// ── USB composite device (CDC ACM + MIDI) ───────────────────────

#define SP_USB_VID  0x1209
#define SP_USB_PID  0x0001

USBD_DEVICE_DEFINE(sp_usbd,
                   DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)),
                   SP_USB_VID, SP_USB_PID);

USBD_DESC_LANG_DEFINE(sp_lang);
USBD_DESC_MANUFACTURER_DEFINE(sp_mfr, "Teenage Engineering");
USBD_DESC_PRODUCT_DEFINE(sp_product, "SP-1 MIDI Controller");
USBD_DESC_CONFIG_DEFINE(sp_fs_cfg, "FS Configuration");

USBD_CONFIGURATION_DEFINE(sp_fs_config, 0, 125, &sp_fs_cfg);

static struct usbd_context *init_usb(void) {
    int err;

    printk("USB: adding descriptors\r\n");
    err = usbd_add_descriptor(&sp_usbd, &sp_lang);
    if (err) { printk("USB lang desc: %d\r\n", err); return nullptr; }

    err = usbd_add_descriptor(&sp_usbd, &sp_mfr);
    if (err) { printk("USB mfr desc: %d\r\n", err); return nullptr; }

    err = usbd_add_descriptor(&sp_usbd, &sp_product);
    if (err) { printk("USB product desc: %d\r\n", err); return nullptr; }

    printk("USB: adding FS configuration\r\n");
    err = usbd_add_configuration(&sp_usbd, USBD_SPEED_FS, &sp_fs_config);
    if (err) { printk("USB config: %d\r\n", err); return nullptr; }

    printk("USB: registering all classes\r\n");
    err = usbd_register_all_classes(&sp_usbd, USBD_SPEED_FS, 1, nullptr);
    if (err) { printk("USB register classes: %d\r\n", err); return nullptr; }

    // Composite device: use IAD triple (Misc/0x02/0x01)
    usbd_device_set_code_triple(&sp_usbd, USBD_SPEED_FS,
                                USB_BCC_MISCELLANEOUS, 0x02, 0x01);

    printk("USB: init\r\n");
    err = usbd_init(&sp_usbd);
    if (err) { printk("USB init: %d\r\n", err); return nullptr; }

    printk("USB: enable\r\n");
    err = usbd_enable(&sp_usbd);
    if (err) { printk("USB enable: %d\r\n", err); return nullptr; }

    printk("USB: composite device ready\r\n");
    return &sp_usbd;
}

// ── USB MIDI device from device tree ────────────────────────────

#define USB_MIDI_DT_NODE DT_NODELABEL(usb_midi)
static const struct device *const midi_dev = DEVICE_DT_GET(USB_MIDI_DT_NODE);

// ── Fader ADC channels ──────────────────────────────────────────

static const struct adc_dt_spec fader1_adc = ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), fader1);
static const struct adc_dt_spec fader2_adc = ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), fader2);
static const struct adc_dt_spec fader3_adc = ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), fader3);
static const struct adc_dt_spec fader4_adc = ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), fader4);

// ── Globals ─────────────────────────────────────────────────────

static midi::MidiController g_midi;
static leds::Leds g_leds;
static power::PowerManager g_power;

// sp-1ral: SDK hooks (sprl/sprl.h), run right before sprl_exit() reboots (Track1+Track4
// held CONFIG_SPRL_EXIT_HOLD_MS) and before sprl_poweroff() (Function 3 s). Notes may still
// be sounding on the host: All Notes Off (CC 123) on the one channel this app plays
// (kMidiChannel). usbd_midi_send() only queues it and submits tx_work to the system
// workqueue; the sprl.h contract runs hooks on the kit's end thread (never the system
// workqueue), so the 20 ms sleep lets tx_work put it on the bus. Bounded well inside
// CONFIG_SPRL_HOOK_MAX_MS (2 s).
static void all_notes_off() {
    g_midi.send_cc(123, 0);
    k_msleep(20);
}

extern "C" void sprl_on_exit(void) { all_notes_off(); }
extern "C" void sprl_on_poweroff(void) { all_notes_off(); }

// ── Hang probe ──────────────────────────────────────────────────
// sp-1ral: on U1 (2026-12-16) the app went silent (keys, shell, Function power-off) while
// USB stayed enumerated: the system workqueue had stopped. A heartbeat work item on the
// system workqueue stamps beat_ms every 500 ms; it does NOT feed the WDT (the SDK kit owns
// feeding). Once the heartbeat is 2 s stale, a 250 ms timer ISR notes the thread it
// interrupted plus that thread's stacked PC/LR: "idle" means the workqueue is blocked, any
// other thread is likely the one spinning. After the reset, relaunch the app and run `diag`
// on the CDC ACM shell; addr2line the PC/LR against build/midi/zephyr/zephyr.elf.
// Limit: RAM survival across the reset is best effort (the TE bootloader and the
// launcher run in between); a bad magic just means "no record".
#define HANG_MAGIC 0x48414E47u /* "HANG" */
struct hang_rec {
    uint32_t magic, pc, lr, at_ms;
    char thread[16];
};
static __noinit struct hang_rec hang_now;
static struct hang_rec hang_prev;
static struct k_work_delayable beat_work;
static struct k_timer probe_timer;
static atomic_t beat_ms;

static void beat_fn(struct k_work*) {
    atomic_set(&beat_ms, (atomic_val_t)k_uptime_get_32());
    k_work_schedule(&beat_work, K_MSEC(500));
}

static void probe_fn(struct k_timer*) {
    if (hang_now.magic == HANG_MAGIC ||
        k_uptime_get_32() - (uint32_t)atomic_get(&beat_ms) < 2000U) {
        return;
    }
    // Interrupted thread's basic exception frame: r0-r3, r12, lr, pc, xpsr.
    const uint32_t *frame = (const uint32_t *)__get_PSP();
    const char *name = k_thread_name_get(k_current_get());
    hang_now.pc = frame[6];
    hang_now.lr = frame[5];
    hang_now.at_ms = k_uptime_get_32();
    strncpy(hang_now.thread, name ? name : "?", sizeof(hang_now.thread) - 1);
    hang_now.thread[sizeof(hang_now.thread) - 1] = '\0';
    hang_now.magic = HANG_MAGIC;
}

static void hang_probe_start() {
    hang_prev = hang_now;
    hang_now.magic = 0;
    atomic_set(&beat_ms, (atomic_val_t)k_uptime_get_32());
    k_work_init_delayable(&beat_work, beat_fn);
    k_work_schedule(&beat_work, K_NO_WAIT);
    k_timer_init(&probe_timer, probe_fn, nullptr);
    k_timer_start(&probe_timer, K_MSEC(250), K_MSEC(250));
}

static int cmd_diag(const struct shell *sh, size_t, char **) {
    if (hang_prev.magic != HANG_MAGIC) {
        shell_print(sh, "no hang record (RESETREAS 0x%08x)", sprl_reset_reason());
        return 0;
    }
    shell_print(sh, "hang at %u ms: thread \"%s\" pc 0x%08x lr 0x%08x (RESETREAS 0x%08x)",
                hang_prev.at_ms, hang_prev.thread, hang_prev.pc, hang_prev.lr,
                sprl_reset_reason());
    return 0;
}
SHELL_CMD_REGISTER(diag, NULL, "Hang record from the previous run", cmd_diag);

// ── UMP Stream Responder ────────────────────────────────────────

static const struct ump_endpoint_dt_spec ump_ep_dt =
    UMP_ENDPOINT_DT_SPEC_GET(USB_MIDI_DT_NODE);

static const struct ump_stream_responder_cfg responder_cfg =
    UMP_STREAM_RESPONDER(midi_dev, midi::send_ump, &ump_ep_dt);  // sp-1ral: locked send

// ── USB MIDI callbacks ──────────────────────────────────────────

static void on_midi_rx(const struct device*, const struct midi_ump ump) {
    if (UMP_MT(ump) == UMP_MT_UMP_STREAM) {
        ump_stream_respond(&responder_cfg, ump);
        return;
    }
    g_midi.on_rx(ump);
}

static void on_midi_ready(const struct device*, const bool ready) {
    LOG_INF("USB MIDI %s", ready ? "ready" : "disconnected");
    g_midi.ready.store(ready, std::memory_order_relaxed);

    // Status LED: play LED 1
    g_leds.set_play(0, ready ? 128 : 0);
}

static const struct usbd_midi_ops midi_ops = {
    .rx_packet_cb = on_midi_rx,
    .ready_cb = on_midi_ready,
};

// ── Input subsystem callback (buttons → MIDI) ───────────────────

static void on_input_event(struct input_event *evt, void*) {
    if (evt == nullptr || evt->type != INPUT_EV_KEY) {
        return;
    }

    // Only act on press edges (not release) for toggle controls
    const bool pressed = (evt->value != 0);

    switch (evt->code) {
    // ── Track buttons → MIDI notes (offset by current octave) ────
    // sp-1ral: Track1+Track4 is also the SDK's exit gesture. The chord sends
    // note-on for both notes at once; held 3 s (CONFIG_SPRL_EXIT_HOLD_MS in
    // prj.conf), the kit exits on release and sprl_on_exit() sends All Notes
    // Off first. Released sooner, it is just a two-note chord.
    case INPUT_KEY_1:
    case INPUT_KEY_2:
    case INPUT_KEY_3:
    case INPUT_KEY_4: {
        const int base = midi::kNoteTrack1 + (evt->code - INPUT_KEY_1);
        const int note = base + (g_midi.octave_offset * 12);
        if (note >= 0 && note <= 127) {
            g_midi.send_note(static_cast<uint8_t>(note), pressed);
        }
        const int led_idx = evt->code - INPUT_KEY_1;
        if (led_idx < leds::kNumTrack) {
            g_leds.set_track(led_idx, pressed ? 200 : 0);
        }
        break;
    }

    // ── Play → MMC Play/Stop toggle ─────────────────────────────
    case INPUT_KEY_PLAY:
        if (pressed) {
            g_midi.playing = !g_midi.playing;
            g_midi.send_mmc(g_midi.playing ? midi::kMmcPlay : midi::kMmcStop);
        }
        break;

    // ── Rockers → octave shift ──────────────────────────────────
    case INPUT_KEY_FASTFORWARD:
        if (pressed && g_midi.octave_offset < 5) {
            g_midi.octave_offset++;
            LOG_INF("Octave: %+d (base C%d)",
                    g_midi.octave_offset,
                    (midi::kNoteTrack1 / 12) + g_midi.octave_offset - 1);
        }
        break;
    case INPUT_KEY_BACK:
        if (pressed && g_midi.octave_offset > -5) {
            g_midi.octave_offset--;
            LOG_INF("Octave: %+d (base C%d)",
                    g_midi.octave_offset,
                    (midi::kNoteTrack1 / 12) + g_midi.octave_offset - 1);
        }
        break;

    // ── Volume up/down → CC 7 step ──────────────────────────────
    case INPUT_KEY_VOLUMEUP:
        if (pressed && g_midi.volume_level < 127) {
            g_midi.volume_level = static_cast<uint8_t>(
                std::min<int>(g_midi.volume_level + 10, 127));
            g_midi.send_cc(midi::kCcVolume, g_midi.volume_level);
        }
        break;
    case INPUT_KEY_VOLUMEDOWN:
        if (pressed && g_midi.volume_level > 0) {
            g_midi.volume_level = static_cast<uint8_t>(
                std::max<int>(g_midi.volume_level - 10, 0));
            g_midi.send_cc(midi::kCcVolume, g_midi.volume_level);
        }
        break;

    // ── Function → MMC Record on/off toggle ─────────────────────
    // sp-1ral: a 3 s hold is the kit's power-off (function_longpress ->
    // INPUT_KEY_POWER -> sprl_poweroff()); the press edge still toggles record.
    case INPUT_KEY_MENU:
        if (pressed) {
            g_midi.recording = !g_midi.recording;
            g_midi.send_mmc(g_midi.recording
                ? midi::kMmcRecordOn : midi::kMmcRecordOff);
        }
        break;

    default:
        break;
    }
}
INPUT_CALLBACK_DEFINE(NULL, on_input_event, NULL);

// sp-1ral: fader channel setup + reads run here, on the system workqueue (see
// MidiController::poll_faders()); upstream did both on main.
static void fader_fn(struct k_work*) { g_midi.poll_faders(); }
K_WORK_DEFINE(fader_work, fader_fn);

// ── main ────────────────────────────────────────────────────────

int main(void) {
    // sp-1ral: upstream started its own WDT channel here (core::watchdog, fed by main's
    // HSM). The SDK kit feeds the bootloader's WDT now.
    hang_probe_start();
    struct sprl_handoff ho;
    LOG_INF("sp-1ral: handoff %s, RESETREAS 0x%08x",
            sprl_handoff_read(&ho) ? "valid" : "empty", sprl_reset_reason());

    LOG_INF("Stem Player MIDI Controller Booting...");

    // ── USB composite device (CDC ACM console + MIDI) ───────────
    if (init_usb() == nullptr) {
        LOG_ERR("USB init failed");
    } else {
        LOG_INF("USB composite device ready (CDC ACM + MIDI)");
    }

    // ── LEDs ────────────────────────────────────────────────────
    g_leds.track[0] = PWM_DT_SPEC_GET(DT_NODELABEL(led_track_1));
    g_leds.track[1] = PWM_DT_SPEC_GET(DT_NODELABEL(led_track_2));
    g_leds.track[2] = PWM_DT_SPEC_GET(DT_NODELABEL(led_track_3));
    g_leds.track[3] = PWM_DT_SPEC_GET(DT_NODELABEL(led_track_4));
    g_leds.play[0] = PWM_DT_SPEC_GET(DT_NODELABEL(led_play_1));
    g_leds.play[1] = PWM_DT_SPEC_GET(DT_NODELABEL(led_play_2));
    g_leds.play[2] = PWM_DT_SPEC_GET(DT_NODELABEL(led_play_3));
    g_leds.play[3] = PWM_DT_SPEC_GET(DT_NODELABEL(led_play_4));
    g_leds.all_off();

    // ── Power monitor ───────────────────────────────────────────
    g_power.init();

    // ── MIDI controller ─────────────────────────────────────────
    g_midi.midi_dev = midi_dev;
    g_midi.track_led_pwm = g_leds.track.data();
    g_midi.fader_adc = {fader1_adc, fader2_adc, fader3_adc, fader4_adc};

    if (device_is_ready(midi_dev)) {
        usbd_midi_set_ops(midi_dev, &midi_ops);
        LOG_INF("USB MIDI configured");
    } else {
        LOG_ERR("MIDI device not ready");
    }

    // ── Start HSM ───────────────────────────────────────────────
    app::AppMachine machine{};
    machine.midi = &g_midi;
    machine.leds = &g_leds;
    machine.fader_work = &fader_work;

    LOG_INF("Boot complete, entering HSM");
    app::run(machine);

    return 0;
}
