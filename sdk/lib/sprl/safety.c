/*
 * sp-1ral safety kit (CONFIG_SPRL_SAFETY). Sources for every pin/number are
 * next to it. sp1-midi = ericlewis/sp1-midi @ 43f5eae; guide =
 * https://marcabisamra.github.io/sp1-firmware-guide/ (cited as [guide: <page> § <section>]).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/fatal.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/pm/device.h>
#include <sprl/sprl.h>
#include "hw.h"

LOG_MODULE_REGISTER(sprl, CONFIG_SPRL_LOG_LEVEL);

/* TE bootloader leaves a ~5 s WDT running [guide: wiki.html § Compiling for the
 * bootloader: the bootloader starts the WDT, an unfed app resets after 5 s; sp1-midi subsys/system/Watchdog.cpp]. Feed well inside it.
 * CONFIG_SPRL_WDT_TIMER_FEED (default y) feeds from a timer ISR, which only catches
 * IRQ-level hangs; n = the app feeds from its threads (Kconfig help has the trade-off).
 * The kit never starts the WDT (research Q7.5 suggests it; not done: a WDT we start
 * can't be stopped, and nothing has run on hardware yet).
 */
#define WDT_FEED_MS          1000
/* Track1+Track4: hold [guide: looper.html § Robustness: the looper
 * recovers on a Track 1 + Track 4 hold of about 1.2 s], then wait for
 * release, because the TE bootloader enters DFU if 1+4 are held at reset [research S2].
 */
#define EXIT_RELEASE_MAX_MS  10000
/* sp1-midi app/AppStateMachine.cpp kFnReleaseStableMs */
#define FN_RELEASE_STABLE_MS 30
/* Stuck/misread Function line: SYSTEM_OFF anyway after this. The level
 * wake then fires at once and the device reboots, which beats a WDT-fed hang.
 */
#define FN_RELEASE_MAX_MS    5000
/* CYBT reset P0.10 active-low [sp1-midi stem_player.dts board_ctrl/bt_transport_reset;
 * guide: power.html § The clean power-down sequence]. That node has no binding, so DT gives no macros for it.
 */
#define BT_RESET_PIN         10

static uint32_t reset_reason;

uint32_t sprl_reset_reason(void)
{
	return reset_reason;
}

/* ---- watchdog ---- */

void sprl_wdt_feed(void)
{
	z_sprl_hw_wdt_feed();
}

/* While an exit/poweroff hook runs, the timer feeds only until hook_end (32-bit ms
 * uptime, atomics so the ISR never sees a torn value).
 */
static atomic_t hook_on;
static atomic_t hook_end;

static void wdt_timer_fn(struct k_timer *t)
{
	ARG_UNUSED(t);
	if (!atomic_get(&hook_on) ||
	    (int32_t)(k_uptime_get_32() - (uint32_t)atomic_get(&hook_end)) < 0) {
		sprl_wdt_feed();
	}
}

static K_TIMER_DEFINE(wdt_timer, wdt_timer_fn, NULL);

/* Thread-fed builds (SPRL_WDT_TIMER_FEED=n): a stuck app stops feeding, and a WDT reset
 * with Track1+4 held puts the TE bootloader into DFU. So the timer feeds
 * while a kit gesture is in progress, and only then: exit combo held (armed after
 * SPRL_EXIT_HOLD_MS) or armed (canceled after EXIT_RELEASE_MAX_MS), Function held (POWER
 * after 3 s, then sprl_poweroff() feeds its own bounded wait). Gesture over = feeding stops.
 */
#define G_EXIT BIT(0)
#define G_FN   BIT(1)
static atomic_t gestures;

static __maybe_unused void gesture_feed(atomic_val_t g, bool on)
{
	atomic_val_t old;

	if (IS_ENABLED(CONFIG_SPRL_WDT_TIMER_FEED)) {
		return; /* the timer feeds anyway */
	}
	old = on ? atomic_or(&gestures, g) : atomic_and(&gestures, ~g);
	if (on && !old) {
		sprl_wdt_feed();
		k_timer_start(&wdt_timer, K_MSEC(WDT_FEED_MS), K_MSEC(WDT_FEED_MS));
	} else if (!on && old == g) {
		k_timer_stop(&wdt_timer);
	}
}

__weak void sprl_on_exit(void)
{
}

__weak void sprl_on_poweroff(void)
{
}

/* Run an app hook with a bounded WDT window (CONFIG_SPRL_HOOK_MAX_MS). Only ever on the
 * kit's end thread (z_sprl_end_thread() below); a nested sprl_exit()/sprl_poweroff()
 * from inside a hook skips the hook instead of recursing.
 */
void z_sprl_run_hook(void (*hook)(void))
{
	if (atomic_get(&hook_on)) {
		return;
	}
	/* Never the system workqueue, so a sleeping hook can't stall what it needs. */
	__ASSERT_NO_MSG(k_current_get() != k_work_queue_thread_get(&k_sys_work_q));
	sprl_wdt_feed();
	atomic_set(&hook_end, (atomic_val_t)(k_uptime_get_32() + CONFIG_SPRL_HOOK_MAX_MS));
	atomic_set(&hook_on, 1);
	hook();
	atomic_set(&hook_on, 0);
	sprl_wdt_feed();
}

static int safety_early_init(void)
{
	reset_reason = z_sprl_hw_resetreas_take();
	sprl_wdt_feed();
	return 0;
}
SYS_INIT(safety_early_init, PRE_KERNEL_1, 0);

/* An unplug-caused USB wake goes back off before anything runs, so it can't consume GPREGRET2,
 * RESETREAS or the handoff block: EARLY, priority 0. Apps' own EARLY hooks use priority 1 or later.
 */
static int false_usb_wake_init(void)
{
	z_sprl_hw_false_usb_wake();
	return 0;
}
SYS_INIT(false_usb_wake_init, EARLY, 0);

#ifdef CONFIG_SPRL_WDT_TIMER_FEED
static int safety_timer_init(void)
{
	sprl_wdt_feed();
	k_timer_start(&wdt_timer, K_MSEC(WDT_FEED_MS), K_MSEC(WDT_FEED_MS));
	return 0;
}
SYS_INIT(safety_timer_init, POST_KERNEL, 0);
#endif

/* ---- fatal error -> reboot ---- */

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	ARG_UNUSED(esf);
	LOG_PANIC();
	LOG_ERR("fatal error %u -> reboot", reason);
	/* Tell the launcher: menu, not a relaunch. A standalone build ignores it. */
	sprl_gpregret2_set(SPRL_GPREGRET2_FAULT);
	z_sprl_hw_reboot(Z_SPRL_HW_FAULT);
}

/* ---- power-off ---- */

/* Pins below come from the sp1.dts nodes (= sp1-midi stem_player.dts). */
static const struct gpio_dt_spec cs42l42_rst = GPIO_DT_SPEC_GET(DT_NODELABEL(cs42l42), reset_gpios);
static const struct gpio_dt_spec tas2505_rst = GPIO_DT_SPEC_GET(DT_NODELABEL(tas2505), reset_gpios);
static const struct gpio_dt_spec emmc_pwr = GPIO_DT_SPEC_GET(DT_NODELABEL(emmc), supply_gpios);
static const struct gpio_dt_spec emmc_rst = GPIO_DT_SPEC_GET(DT_NODELABEL(emmc), reset_gpios);
static const struct gpio_dt_spec btn_rail = GPIO_DT_SPEC_GET(DT_NODELABEL(btn_com_reg), enable_gpios);
static const struct gpio_dt_spec fn_btn = GPIO_DT_SPEC_GET(DT_NODELABEL(button_fnc), gpios);

#define OSC_HOG DT_NODELABEL(osc_en_hog)
#define LED_SPEC(n) PWM_DT_SPEC_GET(n),
static const struct pwm_dt_spec leds[] = {DT_FOREACH_CHILD(DT_PATH(leds), LED_SPEC)};

/* Order: ref references/05-power-and-battery.md "Power-down in custom firmware" =
 * [guide: power.html § The clean power-down sequence]. Steps 1-6 are best effort.
 */
/* Hardware-test knobs (apps/spike `spike offx`), not API: both false = the normal sequence. */
struct z_sprl_poweroff_opts { bool drop_btn_rail; bool no_fn_wake; } z_sprl_poweroff_opts;

FUNC_NORETURN void sprl_poweroff(void)
{
	z_sprl_end_thread(Z_SPRL_END_POWEROFF);
	LOG_INF("power off");
	z_sprl_run_hook(sprl_on_poweroff);

	/* 1. codecs into reset (CS42L42 P0.15, TAS2505 P0.09) */
	(void)gpio_pin_configure_dt(&cs42l42_rst, GPIO_OUTPUT_ACTIVE);
	(void)gpio_pin_configure_dt(&tas2505_rst, GPIO_OUTPUT_ACTIVE);

	/* 2. BT: assert reset, then de-power its UART (pins -> sleep state) */
	(void)gpio_pin_configure(DEVICE_DT_GET(DT_NODELABEL(gpio0)), BT_RESET_PIN,
				 GPIO_OUTPUT_LOW);
#ifdef CONFIG_PM_DEVICE
	(void)pm_device_action_run(DEVICE_DT_GET(DT_NODELABEL(uart0)), PM_DEVICE_ACTION_SUSPEND);
#endif

	/* 3. LEDs off */
	for (size_t i = 0; i < ARRAY_SIZE(leds); i++) {
		(void)pwm_set_pulse_dt(&leds[i], 0);
	}

	/* 4. eMMC supply off (P0.14), reset asserted (P1.08) */
	(void)gpio_pin_configure_dt(&emmc_pwr, GPIO_OUTPUT_INACTIVE);
	(void)gpio_pin_configure_dt(&emmc_rst, GPIO_OUTPUT_ACTIVE);

	/* 5. The button common rail (P1.10) stays on: off, Function (P0.27) falls to "pressed" once USB
	 * power goes and wakes the device at once (U1, 2026-12-16). 6. 3.072 MHz osc off (P0.13).
	 */
	if (z_sprl_poweroff_opts.drop_btn_rail) {
		(void)gpio_pin_configure_dt(&btn_rail, GPIO_OUTPUT_INACTIVE);
	}
	(void)gpio_pin_configure(DEVICE_DT_GET(DT_PARENT(OSC_HOG)),
				 DT_GPIO_HOG_PIN_BY_IDX(OSC_HOG, 0),
				 GPIO_OUTPUT_INACTIVE | DT_GPIO_HOG_FLAGS_BY_IDX(OSC_HOG, 0));

	/* Wait for Function release, or the wake-on-press fires at once
	 * (sp1-midi AppStateMachine.cpp deep_sleep_run). Bounded, fed here (thread-fed
	 * builds have no timer).
	 */
	(void)gpio_pin_configure_dt(&fn_btn, GPIO_INPUT);
	int64_t end = k_uptime_get() + FN_RELEASE_MAX_MS;

	for (int stable = 0; stable < FN_RELEASE_STABLE_MS && k_uptime_get() < end;
	     stable += 10) {
		sprl_wdt_feed();
		if (gpio_pin_get_dt(&fn_btn) > 0) {
			stable = -10;
		}
		k_msleep(10);
	}

	/* Wake source: Function button level (sp1-midi PowerManager::prepare_for_system_off).
	 * USB attach also wakes [guide: power.html § The clean power-down sequence].
	 */
	(void)gpio_pin_interrupt_configure_dt(&fn_btn, z_sprl_poweroff_opts.no_fn_wake
							  ? GPIO_INT_DISABLE : GPIO_INT_LEVEL_ACTIVE);
	z_sprl_hw_poweroff();
}

/* ---- end thread ----
 * sprl_exit() and sprl_poweroff() (hooks included) run only here: a dedicated cooperative
 * thread, never the system workqueue or an ISR, so a hook may sleep while the system
 * workqueue (USB class TX work, input drivers) keeps running. Cooperative, so app
 * threads can't starve it; it yields whenever a hook or the Function-release wait sleeps.
 * The first request wins.
 */
#define END_PRIO K_PRIO_COOP(CONFIG_NUM_COOP_PRIORITIES - 2) /* just above sys wq (-1) */

static atomic_t end_req;
static K_SEM_DEFINE(end_sem, 0, 1);

static void end_main(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);
	k_sem_take(&end_sem, K_FOREVER);
	if (atomic_get(&end_req) == Z_SPRL_END_POWEROFF) {
		sprl_poweroff();
	}
	sprl_exit();
}
K_THREAD_DEFINE(sprl_end_tid, CONFIG_SPRL_HOOK_STACK_SIZE, end_main, NULL, NULL, NULL, END_PRIO,
		0, 0);

/* Never blocks: safe from the input path (system workqueue under INPUT_MODE_SYNCHRONOUS). */
static void end_request(atomic_val_t what)
{
	if (atomic_cas(&end_req, 0, what)) {
		k_sem_give(&end_sem);
	}
}

/* Entry of sprl_exit()/sprl_poweroff(): returns only on the end thread. Any other thread
 * hands the job over and is parked for good (not an ISR: it would sleep there).
 */
void z_sprl_end_thread(int what)
{
	if (k_current_get() == sprl_end_tid) {
		return;
	}
	__ASSERT(!k_is_in_isr(), "sprl_exit()/sprl_poweroff() from an ISR");
	end_request(what);
	for (;;) {
		k_sleep(K_FOREVER);
	}
}

/* ---- buttons ---- */

#if defined(CONFIG_SPRL_EXIT_GESTURE)
/* Track keys come from adc_keys_track. The T1+T4 ladder level (1178 mV) is listed
 * under both track_1 and track_4 in sp1-midi stem_player.dts, and Zephyr's adc-keys
 * driver presses every key sharing the closest threshold (input_adc_keys.c).
 * Hold -> LEDs on (ack) -> all Track keys up -> sprl_exit(). Never reboots with 1+4
 * held: the TE bootloader's own scan would enter DFU. During the ack, pressing any other
 * key cancels (an instrument app's player holding 1+4 by accident keeps playing).
 */
#define EXIT_COMBO (BIT(0) | BIT(3))
static atomic_t tracks;
static atomic_t exit_armed;

static void exit_ack(bool on)
{
	for (size_t i = 0; i < ARRAY_SIZE(leds); i++) {
		(void)pwm_set_pulse_dt(&leds[i], on ? leds[i].period / 2 : 0);
	}
}

static void exit_cancel(const char *why)
{
	if (atomic_cas(&exit_armed, 1, 0)) {
		LOG_INF("exit canceled: %s", why);
		exit_ack(false);
		gesture_feed(G_EXIT, false);
	}
}

static void exit_timeout_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	exit_cancel("Track1+Track4 not released");
}
static K_WORK_DELAYABLE_DEFINE(exit_timeout, exit_timeout_fn);

static void exit_hold_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	if (atomic_get(&tracks) == EXIT_COMBO && atomic_cas(&exit_armed, 0, 1)) {
		LOG_INF("Track1+Track4 held -> launcher on release");
		exit_ack(true);
		k_work_schedule(&exit_timeout, K_MSEC(EXIT_RELEASE_MAX_MS));
	}
}
static K_WORK_DELAYABLE_DEFINE(exit_hold, exit_hold_fn);

static void on_track(uint16_t code, int32_t value)
{
	atomic_val_t t = atomic_get(&tracks);

	WRITE_BIT(t, code - INPUT_KEY_1, value);
	atomic_set(&tracks, t);
	if (atomic_get(&exit_armed)) {
		if (t == 0 && atomic_cas(&exit_armed, 1, 0)) {
			(void)k_work_cancel_delayable(&exit_timeout);
			gesture_feed(G_EXIT, false); /* sprl_exit() feeds before its hook */
			end_request(Z_SPRL_END_EXIT);
		}
		return;
	}
	if (t == EXIT_COMBO) {
		k_work_schedule(&exit_hold, K_MSEC(CONFIG_SPRL_EXIT_HOLD_MS));
		gesture_feed(G_EXIT, true);
	} else {
		(void)k_work_cancel_delayable(&exit_hold);
		gesture_feed(G_EXIT, false);
	}
}
#endif

static void on_input(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);
	if (evt->type != INPUT_EV_KEY) {
		return;
	}
#if defined(CONFIG_SPRL_POWER_KEY)
	if (evt->code == INPUT_KEY_POWER && evt->value) {
		end_request(Z_SPRL_END_POWEROFF); /* function_longpress: 3 s on Function */
	}
	if (evt->code == INPUT_KEY_MENU) {
		gesture_feed(G_FN, evt->value);
	}
#endif
#if defined(CONFIG_SPRL_EXIT_GESTURE)
	if (evt->value && evt->code != INPUT_KEY_1 && evt->code != INPUT_KEY_4 &&
	    atomic_get(&exit_armed)) {
		(void)k_work_cancel_delayable(&exit_timeout);
		exit_cancel("another key pressed");
	}
	if (evt->code >= INPUT_KEY_1 && evt->code <= INPUT_KEY_4) {
		on_track(evt->code, evt->value);
	}
#endif
}
INPUT_CALLBACK_DEFINE(NULL, on_input, NULL);
