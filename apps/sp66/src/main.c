/*
 * From dustMason/sp-66 @ 54555f7, firmware/src/main.c (MIT, Copyright (c) 2026
 * Jordan Sitkin; apps/sp66/NOTICE and licenses/). sp-1ral changes are marked "sp-1ral:";
 * apps/sp66/README.md lists them.
 *
 * SPDX-License-Identifier: MIT
 */
#include "codecs.h"
#include "controls.h"
#include "usb_midi.h"

#include <soc.h>
#include <string.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/printk.h>
#include <sprl/sprl.h>

enum {
    RATE = 48000,
    FRAMES = 64,
    BLOCK_BYTES = FRAMES * 2 * sizeof(int16_t),
    QUEUE = CONFIG_I2S_NRFX_TX_BLOCK_COUNT,
    BLOCK_BUDGET = 64000000u * FRAMES / RATE,
    FADER_MAX_RAW = 3701,
    CODEC_START_TIMEOUT_MS = 2500,
    AUDIO_STALL_TIMEOUT_MS = 500,
    FN_PIN = 27,
    CHARGE_ENABLE_PIN = 21,
    /* sp-1ral: BTN_COM_PIN (P1.10) dropped: the board's btn_com_reg drives it.
     * USB_POWER_GOOD_PIN dropped with idle_until_wake() (sprl_poweroff() does it). */
};

K_MEM_SLAB_DEFINE_STATIC(audio_blocks, BLOCK_BYTES, QUEUE + 4, 4);
K_MSGQ_DEFINE(input_scans, sizeof(Tr66Input), 8, 4);

static const struct device *const i2s = DEVICE_DT_GET(DT_NODELABEL(i2s0));
static const struct device *const gpio0 = DEVICE_DT_GET(DT_NODELABEL(gpio0));
static const struct device *const gpio1 = DEVICE_DT_GET(DT_NODELABEL(gpio1));

/* sp-1ral: the LEDs go through sprl_led_set() (the kit's LED lock, the board's 1.024 ms
 * period) instead of pwm_set_cycles() on PWM2/PWM3 with a 1 ms period: the kit's exit
 * acknowledgment and power-off write the same channels, and the nRF PWM keeps one period
 * per instance. Same order as upstream: 0-3 = Track 1-4 (PWM2 0-3), 4-7 = PWM3 3..0. */
#define LED(node) PWM_DT_SPEC_GET(DT_NODELABEL(node))
static const struct pwm_dt_spec leds[] = {
    LED(led_track_1), LED(led_track_2), LED(led_track_3), LED(led_track_4),
    LED(led_play_4), LED(led_play_3), LED(led_play_2), LED(led_play_1),
};

/* sp-1ral: only the faders are read here (names from the board's zephyr,user). Upstream
 * also read both key ladders (AIN0/AIN1) itself; the board's adc-keys drivers own them
 * (the kit's Track1+Track4 exit reads AIN0), so keys arrive as input events below. */
#define FADER(name) ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), name)
static const struct adc_dt_spec inputs[] = {
    FADER(fader1), FADER(fader2), FADER(fader3), FADER(fader4),
};

static Tr66Sequencer seq;
static Tr66Controls controls;
static atomic_t codec_status = ATOMIC_INIT(-EINPROGRESS);
static atomic_t led_state;
static atomic_t power_requested;
static uint8_t prior_leds[8];
static float pcm_gain;
static float mono[FRAMES];
static float side[FRAMES], stereo_width;

/* sp-1ral: keys held, from adc-keys input events. Track: bits 0-3 = Track 1-4, bit 4 = Play.
 * Side: bits 0-3 = rocker back (A), rocker forward (B), volume down, volume up. */
static atomic_t track_held, side_held;
/* sp-1ral: given by main once audio is down; the SDK exit/power-off hooks wait for it. */
static K_SEM_DEFINE(audio_down, 0, 1);

/* Inspect over SWD if available. Kept in RAM and accumulated per session. */
volatile struct {
    uint32_t peak_render_cycles, over_budget, write_errors;
    int status;
    unsigned stage, failed_stage, scans, blocks, scan_phase;
    int adc_status;
    int usb_status;
    uint32_t reset_reason;
    unsigned raw[4];
} tr66_sp1_diagnostics = {.usb_status = -EINPROGRESS};

/* sp-1ral: k_sys_fatal_error_handler() removed: the kit's handler reboots and tells the
 * launcher (GPREGRET2 = FAULT), so the launcher opens its menu instead of relaunching.
 * power_monitor() removed: Function held 1.8 s still shuts down (controls.c, below);
 * held 3 s is the kit's power-off, and held 8 s the kit's dead-man restart (upstream:
 * a 4 s sys_reboot() from its own GPIO poll). */

/* sp-1ral: SDK hooks (sprl/sprl.h), on the kit's end thread before sprl_exit() reboots
 * (Track1+Track4) or sprl_poweroff() powers down. Stop the audio loop and wait until main
 * has stopped I2S and parked the codecs, as upstream did before its power-off. Bounded
 * well inside CONFIG_SPRL_HOOK_MAX_MS (2 s). */
static void stop_audio(void)
{
    atomic_set(&power_requested, 1);
    k_sem_take(&audio_down, K_MSEC(1000));
}

void sprl_on_exit(void)
{
    stop_audio();
}

void sprl_on_poweroff(void)
{
    stop_audio();
}

static void start_usb(void *a, void *b, void *c)
{
    ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
    tr66_sp1_diagnostics.usb_status = sp1_usb_start();
}
K_THREAD_DEFINE(usb_init_thread, 1536, start_usb, NULL, NULL, NULL, 1, 0, 0);

static void diagnostic_console(void *a, void *b, void *c)
{
    ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
    const struct device *console = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
    for (;;) {
        uint32_t dtr = 0;
        if (device_is_ready(console) &&
            uart_line_ctrl_get(console, UART_LINE_CTRL_DTR, &dtr) == 0 && dtr) {
            unsigned char command;
            if (uart_poll_in(console, &command) == 0 && command == 'r')
                sys_reboot(SYS_REBOOT_COLD);
            /* sp-1ral: fault=/pc= (upstream's own fault handler), timeouts= and saadc=
             * (its async ADC reads) dropped; raw= is the four faders. */
            printk("SP66 t=%u stage=%u failed=%u status=%d scans=%u adc=%d blocks=%u "
                   "peak=%u over=%u errors=%u fn=%d reset=%x usb=%d "
                   "phase=%u raw=%u,%u,%u,%u\n",
                   k_uptime_get_32(), tr66_sp1_diagnostics.stage,
                   tr66_sp1_diagnostics.failed_stage,
                   tr66_sp1_diagnostics.status, tr66_sp1_diagnostics.scans,
                   tr66_sp1_diagnostics.adc_status, tr66_sp1_diagnostics.blocks,
                   tr66_sp1_diagnostics.peak_render_cycles,
                   tr66_sp1_diagnostics.over_budget, tr66_sp1_diagnostics.write_errors,
                   gpio_pin_get_raw(gpio0, FN_PIN) == 0,
                   tr66_sp1_diagnostics.reset_reason,
                   tr66_sp1_diagnostics.usb_status,
                   tr66_sp1_diagnostics.scan_phase,
                   tr66_sp1_diagnostics.raw[0], tr66_sp1_diagnostics.raw[1],
                   tr66_sp1_diagnostics.raw[2], tr66_sp1_diagnostics.raw[3]);
        }
        k_msleep(1000);
    }
}
K_THREAD_DEFINE(console_thread, 1536, diagnostic_console, NULL, NULL, NULL, 1, 0, 1000);

static const float volume_gains[] = {
    0.0f, 0.00794f, 0.01122f, 0.01585f, 0.02239f, 0.03162f, 0.04467f, 0.06310f,
    0.08913f, 0.12589f, 0.17783f, 0.25119f, 0.35481f, 0.50119f, 0.70795f, 1.0f,
};

/* sp-1ral: replaces decode_ladder(). Upstream matched one raw level per key, so a chord
 * read as INVALID; here more than one key held is INVALID. All four Track keys at once
 * is Play: on the ladder the two are 3-8 mV apart and adc-keys may pick either (board
 * sp1.dts); upstream's +-25 LSB Play window covered both levels too. */
static enum Tr66ControlKey held_key(atomic_val_t held, enum Tr66ControlKey first)
{
    if (held == 0)
        return TR66_KEY_NONE;
    if (held & (held - 1))
        return TR66_KEY_INVALID;
    return first + __builtin_ctz(held);
}

static void on_key(struct input_event *evt, void *user_data)
{
    ARG_UNUSED(user_data);
    if (evt->type != INPUT_EV_KEY)
        return;
    atomic_t *held;
    unsigned bit;
    switch (evt->code) {
    case INPUT_KEY_1: held = &track_held; bit = 0; break;
    case INPUT_KEY_2: held = &track_held; bit = 1; break;
    case INPUT_KEY_3: held = &track_held; bit = 2; break;
    case INPUT_KEY_4: held = &track_held; bit = 3; break;
    case INPUT_KEY_PLAY: held = &track_held; bit = 4; break;
    case INPUT_KEY_BACK: held = &side_held; bit = 0; break;
    case INPUT_KEY_FASTFORWARD: held = &side_held; bit = 1; break;
    case INPUT_KEY_VOLUMEDOWN: held = &side_held; bit = 2; break;
    case INPUT_KEY_VOLUMEUP: held = &side_held; bit = 3; break;
    default: return;
    }
    if (evt->value)
        atomic_set_bit(held, bit);
    else
        atomic_clear_bit(held, bit);
}
INPUT_CALLBACK_DEFINE(NULL, on_key, NULL);

/* sp-1ral: a blocking adc_read() on the system workqueue, the thread that runs both
 * adc-keys drivers, so only one SAADC conversion is ever in flight. Upstream used
 * adc_read_async() with a 10 ms timeout, then nrfx_saadc_abort() and NRF_SAADC register
 * reads; a lost conversion now stalls the workqueue and the kit resets the device. */
static int read_analog(const struct adc_dt_spec *spec, int16_t *value)
{
    struct adc_sequence sample = {.buffer = value, .buffer_size = sizeof(*value)};
    int rc = adc_sequence_init_dt(spec, &sample);
    if (rc != 0)
        return rc;
    sample.oversampling = 1;
    return adc_read_dt(spec, &sample);
}

static bool read_input(Tr66Input *input)
{
    /* sp-1ral: channel setup moved here from init_controls() (main): adc_channel_setup()
     * takes no ADC lock and fails if adc-keys is mid-conversion. Retried until it works. */
    static bool setup;
    for (unsigned i = 0; !setup && i < ARRAY_SIZE(inputs); ++i) {
        int rc = adc_channel_setup_dt(&inputs[i]);
        tr66_sp1_diagnostics.adc_status = rc;
        if (rc != 0)
            return false;
        setup = i == ARRAY_SIZE(inputs) - 1;
    }
    unsigned raw[ARRAY_SIZE(inputs)];
    for (unsigned i = 0; i < ARRAY_SIZE(inputs); ++i) {
        tr66_sp1_diagnostics.scan_phase = 10 + i;
        int16_t value = 0;
        int rc = read_analog(&inputs[i], &value);
        tr66_sp1_diagnostics.adc_status = rc;
        if (rc != 0)
            return false;
        raw[i] = value > 0 ? value : 0;
        tr66_sp1_diagnostics.raw[i] = raw[i];
    }
    tr66_sp1_diagnostics.scan_phase = 20;
    atomic_val_t track = atomic_get(&track_held);
    input->track = track == 0xf ? TR66_KEY_PLAY : held_key(track, TR66_KEY_T1);
    input->side = held_key(atomic_get(&side_held), TR66_KEY_A);
    /* sp-1ral: raw read: gpio-keys configured the pin active low, so gpio_pin_get() would
     * invert it. Upstream reconfigured the pin itself; the kit's gpio-keys owns it now. */
    input->fn = gpio_pin_get_raw(gpio0, FN_PIN) == 0;
    for (unsigned i = 0; i < ARRAY_SIZE(input->fader); ++i)
        input->fader[i] = MIN(raw[i], FADER_MAX_RAW) * 4095 / FADER_MAX_RAW;
    return true;
}

static void set_leds(unsigned mask)
{
    for (unsigned i = 0; i < ARRAY_SIZE(prior_leds); ++i) {
        uint8_t level = (mask >> (2 * i)) & 3u;
        if (level != prior_leds[i]) {
            tr66_sp1_diagnostics.scan_phase = 30 + i;
            /* sp-1ral: same duty as upstream (0, 1/100, 1/18, 1/4 of the period). */
            const uint32_t period = leds[i].period;
            const uint32_t pulse[] = {0, period / 100, period / 18, period / 4};
            sprl_led_set(&leds[i], pulse[level]);
            prior_leds[i] = level;
        }
    }
    tr66_sp1_diagnostics.scan_phase = 40;
}

static void scan_controls(struct k_work *work)
{
    ++tr66_sp1_diagnostics.scans;
    tr66_sp1_diagnostics.scan_phase = 1;
    static Tr66Input held;
    static unsigned ladder_idle;
    Tr66Input input = {0};
    if (read_input(&input)) {
        /* The ladder loads the fader rail. Freeze positions through a press
         * and its short settling period. Keep the raw button states. */
        if (input.track != TR66_KEY_NONE || input.side != TR66_KEY_NONE)
            ladder_idle = 0;
        else if (ladder_idle < 3)
            ++ladder_idle;
        if (ladder_idle == 3)
            held = input;
        else
            memcpy(input.fader, held.fader, sizeof(input.fader));
        k_msgq_put(&input_scans, &input, K_NO_WAIT);
    }
    set_leds(atomic_get(&led_state));
    static unsigned jack_count;
    if (++jack_count == 4) {
        tr66_sp1_diagnostics.scan_phase = 50;
        sp1_codecs_poll_jack();
        jack_count = 0;
    }
    tr66_sp1_diagnostics.scan_phase = 60;
    k_work_schedule(k_work_delayable_from_work(work), K_MSEC(10));
    tr66_sp1_diagnostics.scan_phase = 61;
}
K_WORK_DELAYABLE_DEFINE(scan_work, scan_controls);

static void start_codecs(struct k_work *work)
{
    ARG_UNUSED(work);
    atomic_set(&codec_status, sp1_codecs_start());
}
K_WORK_DEFINE(codec_start_work, start_codecs);

static int begin_stream(void)
{
    const struct i2s_config config = {
        .word_size = 16, .channels = 2,
        .format = I2S_FMT_DATA_FORMAT_I2S,
        /* sp-1ral: _TARGET, the Zephyr 4.5 names of the deprecated _SLAVE options. */
        .options = I2S_OPT_FRAME_CLK_TARGET | I2S_OPT_BIT_CLK_TARGET,
        .frame_clk_freq = RATE, .block_size = BLOCK_BYTES, .mem_slab = &audio_blocks,
        .timeout = 100,
    };
    int rc = i2s_configure(i2s, I2S_DIR_TX, &config);
    if (rc != 0)
        return rc;
    for (unsigned i = 0; i < QUEUE; ++i) {
        void *data;
        rc = k_mem_slab_alloc(&audio_blocks, &data, K_NO_WAIT);
        if (rc != 0)
            return rc;
        memset(data, 0, BLOCK_BYTES);
        rc = i2s_write(i2s, data, BLOCK_BYTES);
        if (rc != 0) {
            k_mem_slab_free(&audio_blocks, data);
            return rc;
        }
    }
    return i2s_trigger(i2s, I2S_DIR_TX, I2S_TRIGGER_START);
}

/* Keep the complete timed block callable in the ARM build for profiling. */
static __noinline void fill_audio(int16_t *stereo)
{
    float target = tr66_line_gain * volume_gains[controls.volume];
    if (seq.engine == ENGINE_DS64 || seq.next_engine == ENGINE_DS64 ||
        (seq.switch_frames && seq.side_tail != 0.f)) {
        /* The speaker takes only the left lane. Fade to the mono sum as
         * the jack changes state. No I2C transactions on the audio thread. */
        float width = sp1_headphones() ? 1.f : 0.f;
        sp66_seq_render(&seq, mono, side, FRAMES);
        for (unsigned i = 0; i < FRAMES; ++i) {
            pcm_gain += 0.0026f * (target - pcm_gain);
            stereo_width += 0.0026f * (width - stereo_width);
            float d = side[i] * stereo_width;
            float l = (mono[i] + d) * pcm_gain;
            float r = (mono[i] - d) * pcm_gain;
            stereo[2 * i] = (int16_t)(32767.f * CLAMP(l, -1.f, 1.f));
            stereo[2 * i + 1] = (int16_t)(32767.f * CLAMP(r, -1.f, 1.f));
        }
        return;
    }
    tr66_seq_render(&seq, mono, FRAMES);
    for (unsigned i = 0; i < FRAMES; ++i) {
        pcm_gain += 0.0026f * (target - pcm_gain);
        float value = CLAMP(mono[i] * pcm_gain, -1.0f, 1.0f);
        int16_t pcm = (int16_t)(value * 32767.0f);
        stereo[2 * i] = pcm;
        stereo[2 * i + 1] = pcm;
    }
}

static int init_controls(void)
{
    if (!device_is_ready(gpio0) || !device_is_ready(gpio1))
        return -ENODEV;
    memset(prior_leds, 0xff, sizeof(prior_leds));
    /* sp-1ral: no device_init() of PWM2/PWM3 (upstream's board deferred their init; board
     * sp1 starts them at boot), no Function / P1.10 pin setup (the board's gpio-keys and
     * btn_com_reg own them), ADC channel setup moved to read_input(). */
    for (unsigned i = 0; i < ARRAY_SIZE(leds); ++i) {
        if (!pwm_is_ready_dt(&leds[i]))
            return -ENODEV;
    }
    set_leds(3u << 8); /* Light the LED nearest Function while starting. */
    for (unsigned i = 0; i < ARRAY_SIZE(inputs); ++i) {
        if (!adc_is_ready_dt(&inputs[i]))
            return -ENODEV;
    }
    return 0;
}

static int run_audio(void)
{
    bool codecs_ready = false;
    const int64_t codec_deadline = k_uptime_get() + CODEC_START_TIMEOUT_MS;
    int64_t last_write = 0;
    while (!atomic_get(&power_requested)) {
        sprl_wdt_feed(); /* sp-1ral: was sp1_feed_watchdog() */
        const int64_t now = k_uptime_get();
        if (!codecs_ready) {
            int status = atomic_get(&codec_status);
            if (status == 0) {
                codecs_ready = true;
                last_write = now;
                tr66_sp1_diagnostics.stage = 5;
                tr66_sp1_diagnostics.status = 0;
                k_work_schedule(&scan_work, K_NO_WAIT);
            } else if (status != -EINPROGRESS) {
                return status;
            } else if (now >= codec_deadline) {
                return -ETIMEDOUT;
            }
        } else if (now - last_write >= AUDIO_STALL_TIMEOUT_MS) {
            return -ETIMEDOUT;
        }

        bool shutdown = false;
        /* Expire a disconnected clock before Play chooses its clock source. */
        sp1_midi_poll(&seq, controls.initialized);
        Tr66Input input;
        while (k_msgq_get(&input_scans, &input, K_NO_WAIT) == 0)
            shutdown |= tr66_controls_scan(&controls, &seq, input);
        if (shutdown)
            break;

        void *data;
        if (k_mem_slab_alloc(&audio_blocks, &data, K_MSEC(100)) != 0)
            continue;
        uint32_t start = DWT->CYCCNT;
        fill_audio(data);
        uint32_t cycles = DWT->CYCCNT - start;
        tr66_sp1_diagnostics.peak_render_cycles =
            MAX(tr66_sp1_diagnostics.peak_render_cycles, cycles);
        tr66_sp1_diagnostics.over_budget += cycles > BLOCK_BUDGET;

        int rc = i2s_write(i2s, data, BLOCK_BYTES);
        if (rc == 0) {
            ++tr66_sp1_diagnostics.blocks;
            last_write = k_uptime_get();
            if (codecs_ready)
                atomic_set(&led_state, sp66_controls_leds(&controls, &seq, k_uptime_get_32()));
            continue;
        }
        k_mem_slab_free(&audio_blocks, data);
        /* A full TX queue is expected until the headphone codec supplies
         * LRCK. Dropping the stream here may leave it waiting for STOPPED. */
        if (rc != -EAGAIN || codecs_ready)
            ++tr66_sp1_diagnostics.write_errors;
        if (rc == -EAGAIN)
            continue;
        if (!codecs_ready) {
            k_msleep(5); /* Let codec work finish before trying to restart TX. */
            continue;
        }

        i2s_trigger(i2s, I2S_DIR_TX, I2S_TRIGGER_DROP);
        k_msleep(5);
        rc = begin_stream();
        if (rc != 0)
            return rc;
    }
    return 0;
}

int main(void)
{
    /* sp-1ral: the kit reads and clears RESETREAS before main (sprl_reset_reason()), and
     * feeds the WDT; upstream's RESETREAS clear and wdt_install_timeout() are gone. */
    tr66_sp1_diagnostics.reset_reason = sprl_reset_reason();
    sprl_wdt_feed();
    tr66_sp1_diagnostics.stage = 1;
    DCB->DEMCR |= DCB_DEMCR_TRCENA_Msk;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

    tr66_sp1_diagnostics.stage = 2;
    int rc = gpio_pin_configure(gpio0, CHARGE_ENABLE_PIN, GPIO_OUTPUT_LOW);
    if (rc == 0)
        rc = init_controls();
    if (rc == 0) {
        set_leds(3u << 8);
        sprl_wdt_feed();
        tr66_seq_init(&seq, RATE, UINT32_C(14293));
        tr66_controls_init(&controls);
        tr66_sp1_diagnostics.stage = 3;
        rc = gpio_pin_set(gpio0, CHARGE_ENABLE_PIN, 1); /* disable charging while playing */
    }
    if (rc == 0 && device_is_ready(i2s))
        rc = sp1_codecs_power_on();
    else if (rc == 0)
        rc = -ENODEV;
    if (rc == 0)
        rc = begin_stream();

    bool codec_work_started = false;
    if (rc == 0) {
        tr66_sp1_diagnostics.stage = 4;
        /* The codec starts the frame clock before its setup finishes.
         * Keep supplying silence while setup runs on the work queue. */
        rc = k_work_submit(&codec_start_work);
        if (rc >= 0) {
            codec_work_started = true;
            tr66_sp1_diagnostics.status = -EINPROGRESS;
            rc = run_audio();
        }
    }
    tr66_sp1_diagnostics.status = rc;
    if (rc != 0)
        tr66_sp1_diagnostics.failed_stage = tr66_sp1_diagnostics.stage;
    if (codec_work_started) {
        tr66_sp1_diagnostics.stage = 6;
        struct k_work_sync sync;
        k_work_cancel_sync(&codec_start_work, &sync);
        k_work_cancel_delayable_sync(&scan_work, &sync);
    }

    if (device_is_ready(i2s))
        i2s_trigger(i2s, I2S_DIR_TX, I2S_TRIGGER_DROP);
    k_msleep(5);
    /* An I2S slave may never see STOPPED if the frame clock disappeared.
     * Disable the peripheral before parking the codec and its clocks. */
    NRF_I2S->ENABLE = I2S_ENABLE_ENABLE_Disabled;
    gpio_pin_configure(gpio0, 12, GPIO_DISCONNECTED); /* BCLK */
    gpio_pin_configure(gpio0, 11, GPIO_DISCONNECTED); /* LRCK */
    gpio_pin_configure(gpio1, 9, GPIO_DISCONNECTED);  /* SDOUT */
    sp1_codecs_power_off();
    gpio_pin_configure(gpio0, CHARGE_ENABLE_PIN, GPIO_OUTPUT_LOW);
    k_sem_give(&audio_down); /* sp-1ral: an exit/power-off hook may be waiting */
    if (rc != 0) {
        tr66_sp1_diagnostics.stage = 8;
        /* sp-1ral: ends on the kit's power-off (Function 3 s) or exit (Track1+Track4),
         * whose hook sets power_requested; upstream's own Function poll did it at 1.8 s. */
        while (!atomic_get(&power_requested)) {
            set_leds(k_uptime_get_32() % 500 < 250 ? 0xff00u : 0);
            sprl_wdt_feed();
            k_msleep(50);
        }
    }
    /* sp-1ral: upstream's idle_until_wake() (wait for Function release and for USB to be
     * unplugged, Function wake, RESETREAS clear, sys_poweroff()) is sprl_poweroff(), which
     * also wakes on USB. If the kit is already ending (hook), it owns the LEDs and finishes
     * on its own. */
    if (!atomic_get(&power_requested)) {
        set_leds(0);
        sprl_poweroff();
    }
    k_sleep(K_FOREVER);
    return rc;
}
