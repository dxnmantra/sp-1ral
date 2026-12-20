/*
 * sp-1ral safety kit (CONFIG_SPRL_SAFETY). Sources for every pin/number are
 * next to it. sp1-midi = ericlewis/sp1-midi @ 43f5eae; guide =
 * https://marcabisamra.github.io/sp1-firmware-guide/ (cited as [guide: <page> § <section>]).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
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
#include "gesture.h"
#include "hw.h"

LOG_MODULE_REGISTER(sprl, CONFIG_SPRL_LOG_LEVEL);

/* TE bootloader leaves a ~5 s WDT running [guide: wiki.html § Compiling for the
 * bootloader: the bootloader starts the WDT, an unfed app resets after 5 s; sp1-midi subsys/system/Watchdog.cpp].
 * The kit's timer ISR is its only feeder (plus one feed at boot), and it feeds only while
 * the device can still be recovered (wdt_starved() below), like sp1-midi's per-channel
 * deadlines and CircuitPython's main-loop feed. The kit never starts the WDT (research
 * Q7.5 suggests it; not done: a WDT we start can't be stopped).
 */
#define WDT_TICK_MS          500
/* The kit's heartbeat (system workqueue -> input path) must be this fresh. */
#define LIVE_MS              2000
/* sprl_wdt_feed() deadline with CONFIG_SPRL_WDT_APP_FEED ("at least every ~4 s"). */
#define APP_FEED_MS          4000
/* A kit gesture overrides late app channels for at most this long (a stuck key can't). */
#define GESTURE_FEED_MAX_MS  10000
/* Dead-man: Function (P0.27) held this long = stop feeding for good (audit F2). Kconfig
 * bounds it to 8-60 s, and to 8 s unless the app has the restart gesture.
 */
#define DEADMAN_MS           CONFIG_SPRL_DEADMAN_MS
/* One Function hold fires by then, whatever sprl_deadman_defer() did. Without the restart
 * gesture there is no deferral: the cap is the dead-man itself.
 */
#if defined(CONFIG_SPRL_RESTART_KEY)
#define DEADMAN_MAX_MS       CONFIG_SPRL_DEADMAN_MAX_MS
#else
#define DEADMAN_MAX_MS       DEADMAN_MS
#endif
/* End sequence budget past CONFIG_SPRL_HOOK_MAX_MS (driver calls, LEDs, reboot). */
#define END_REST_MS          1000
#define WDT_CHANNELS         4 /* [0] = the app's sprl_wdt_feed() */
/* Track1+Track4: hold [guide: looper.html § Robustness: the looper
 * recovers on a Track 1 + Track 4 hold of about 1.2 s], then wait for
 * release (at most 10 s, gesture.h), because the TE bootloader enters DFU if 1+4 are held
 * at reset [research S2].
 */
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

/* ---- watchdog ----
 * Times are 32-bit ms uptime in atomics, so the ISR never sees a torn value.
 */
static atomic_t live_at;   /* last kit heartbeat seen on the input path */
static atomic_t end_by;    /* 0, or when the exit/poweroff sequence stops being fed */
static atomic_t gestures;  /* G_* bits */
static atomic_t g_since;   /* when the current gesture started */
static atomic_t nch = ATOMIC_INIT(1);
static struct {
	const char *name;
	atomic_t deadline; /* ms, 0 = unused */
	atomic_t fed;
} ch[WDT_CHANNELS] = {{.name = "app (sprl_wdt_feed)"}};

#define G_EXIT BIT(0)
#define G_FN   BIT(1)

static bool late(uint32_t now, const atomic_t *at, uint32_t ms)
{
	return now - (uint32_t)atomic_get(at) >= ms;
}

int sprl_wdt_channel_add(const char *name, uint32_t deadline_ms)
{
	atomic_val_t id;

	if (deadline_ms == 0) {
		return -EINVAL;
	}
	id = atomic_inc(&nch);
	if (id >= WDT_CHANNELS) {
		return -ENOMEM;
	}
	ch[id].name = name;
	atomic_set(&ch[id].fed, (atomic_val_t)k_uptime_get_32());
	atomic_set(&ch[id].deadline, (atomic_val_t)deadline_ms);
	return (int)id;
}

void sprl_wdt_channel_feed(int id)
{
	if (id >= 0 && id < WDT_CHANNELS) {
		atomic_set(&ch[id].fed, (atomic_val_t)k_uptime_get_32());
	}
}

void sprl_wdt_feed(void)
{
	sprl_wdt_channel_feed(0);
}

/* Dead-man: Function held DEADMAN_MS with no other key press -> latched, never fed again.
 * The counts and the latch are ISR state (the WDT timer); a thread reaches them only through
 * one flag, which the timer takes once a tick: sprl_deadman_defer() restarts the DEADMAN_MS
 * count while Function is down, and nothing restarts the DEADMAN_MAX_MS count but Function
 * up. The way out of a hung app, case by case:
 *  (a) every thread stuck: nobody defers, latched at DEADMAN_MS as before.
 *  (b) the thread that reads the keys runs, the app is otherwise broken: an app defers on a
 *      key-down edge only, so Function held with nothing else touched latches at DEADMAN_MS.
 *  (c) phantom presses (a stuck key, a noisy ladder), or an app that defers in a loop or
 *      from a timer by mistake: 1000 calls in a tick are one restart, calls from an ISR are
 *      dropped, and the hold still latches at DEADMAN_MAX_MS.
 *  (d) irq_lock: the timer ISR doesn't run, so nothing feeds (as before).
 * An app that never defers gets the plain DEADMAN_MS hold.
 */
static atomic_t dm_defer;

void sprl_deadman_defer(void)
{
	if (!k_is_in_isr()) {
		atomic_set(&dm_defer, 1);
	}
}

static bool deadman(uint32_t now)
{
	static struct z_sprl_deadman dm;

	return z_sprl_deadman_tick(&dm, now, z_sprl_hw_fn_down(), atomic_clear(&dm_defer) != 0,
				   DEADMAN_MS, DEADMAN_MAX_MS);
}

/* Why the timer must not feed now, or NULL. */
static const char *wdt_starved(uint32_t now)
{
	if (deadman(now)) {
		return "function held";
	}
	if (atomic_get(&end_by)) { /* exit/poweroff: one deadline, nothing else */
		return (int32_t)(now - (uint32_t)atomic_get(&end_by)) < 0 ? NULL
									   : "exit/power-off too slow";
	}
	if (late(now, &live_at, LIVE_MS)) {
		return "system workqueue or input thread stuck";
	}
	if (atomic_get(&gestures) && !late(now, &g_since, GESTURE_FEED_MAX_MS)) {
		return NULL; /* a kit gesture finishes before a reset can catch Track1+4 held */
	}
	for (atomic_val_t i = 0; i < MIN(atomic_get(&nch), WDT_CHANNELS); i++) {
		uint32_t d = (uint32_t)atomic_get(&ch[i].deadline);

		if (d && late(now, &ch[i].fed, d)) {
			return ch[i].name;
		}
	}
	return NULL;
}

static void wdt_timer_fn(struct k_timer *t)
{
	static const char *was;
	const char *why = wdt_starved(k_uptime_get_32());

	ARG_UNUSED(t);
	if (!why) {
		z_sprl_hw_wdt_feed();
	} else if (why != was) {
		LOG_ERR("wdt not fed: %s", why);
	}
	was = why;
}
static K_TIMER_DEFINE(wdt_timer, wdt_timer_fn, NULL);

/* Heartbeat: a system workqueue item reports an input event; the kit's input callback
 * (input thread, or this item under INPUT_MODE_SYNCHRONOUS) notes it in live_at.
 */
#define HEARTBEAT_EV INPUT_EV_VENDOR_START
static void heartbeat_fn(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(heartbeat, heartbeat_fn);

static void heartbeat_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	(void)input_report(NULL, HEARTBEAT_EV, 0, 0, true, K_NO_WAIT);
	k_work_schedule(&heartbeat, K_MSEC(WDT_TICK_MS));
}

/* Exit combo held or armed, Function held: feed past late app channels (a WDT reset with
 * Track1+4 held enters DFU), for at most GESTURE_FEED_MAX_MS per gesture.
 */
static __maybe_unused void gesture_feed(atomic_val_t g, bool on)
{
	atomic_val_t old = on ? atomic_or(&gestures, g) : atomic_and(&gestures, ~g);

	if (on && !old) {
		atomic_set(&g_since, (atomic_val_t)k_uptime_get_32());
	}
}

__weak void sprl_on_exit(void)
{
}

__weak void sprl_on_poweroff(void)
{
}

/* Run an app hook. Only ever on the kit's end thread (z_sprl_end_thread() below), inside
 * the end sequence's one WDT deadline (end_main()); a nested sprl_exit()/sprl_poweroff()
 * from inside a hook skips the hook instead of recursing.
 */
void z_sprl_run_hook(void (*hook)(void))
{
	static bool in_hook;

	if (in_hook) {
		return;
	}
	/* Never the system workqueue, so a sleeping hook can't stall what it needs. */
	__ASSERT_NO_MSG(k_current_get() != k_work_queue_thread_get(&k_sys_work_q));
	in_hook = true;
	hook();
	in_hook = false;
}

static int safety_early_init(void)
{
	reset_reason = z_sprl_hw_resetreas_take();
	z_sprl_hw_wdt_feed();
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

/* The system workqueue is up (K_KERNEL_INIT_POST); boot has LIVE_MS until its first beat. */
static int safety_timer_init(void)
{
	atomic_val_t now = (atomic_val_t)k_uptime_get_32();

	atomic_set(&live_at, now);
	atomic_set(&ch[0].fed, now);
	atomic_set(&ch[0].deadline, IS_ENABLED(CONFIG_SPRL_WDT_APP_FEED) ? APP_FEED_MS : 0);
	z_sprl_hw_wdt_feed();
	k_work_schedule(&heartbeat, K_NO_WAIT);
	k_timer_start(&wdt_timer, K_MSEC(WDT_TICK_MS), K_MSEC(WDT_TICK_MS));
	return 0;
}
SYS_INIT(safety_timer_init, POST_KERNEL, 0);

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

/* PWM drivers aren't safe against two concurrent setters (the kit's exit ack vs an app's
 * LED loop). A mutex, not a spinlock: after a stop, pwm_nrfx waits until its own PWM
 * interrupt reports STOPPED, so a write with interrupts locked could spin forever (and
 * starve the WDT timer). Threads only.
 */
static K_MUTEX_DEFINE(led_lock);
/* The kit draws a gesture's LEDs (exit acknowledgment, restart countdown): app writes wait. */
static bool kit_leds;

static int led_write(const struct pwm_dt_spec *led, uint32_t pulse_ns, bool kit)
{
	int ret = -EBUSY;

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	(void)k_mutex_lock(&led_lock, K_FOREVER);
	if (kit || !kit_leds) {
		ret = pwm_set_pulse_dt(led, pulse_ns);
	}
	k_mutex_unlock(&led_lock);
	return ret;
}

int sprl_led_set(const struct pwm_dt_spec *led, uint32_t pulse_ns)
{
	return led_write(led, pulse_ns, false);
}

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
		(void)led_write(&leds[i], 0, true);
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
#if DT_NODE_EXISTS(DT_NODELABEL(charge_en_hog))
	/* Charging back on (the boot state): an app that turned it off (thermal) must not
	 * leave a plugged-in device uncharged through SYSTEM_OFF, where GPIO levels hold.
	 */
#define CHG_HOG DT_NODELABEL(charge_en_hog)
	(void)gpio_pin_configure(DEVICE_DT_GET(DT_PARENT(CHG_HOG)),
				 DT_GPIO_HOG_PIN_BY_IDX(CHG_HOG, 0),
				 GPIO_OUTPUT_LOW | DT_GPIO_HOG_FLAGS_BY_IDX(CHG_HOG, 0));
#endif

	/* Wait for Function release, or the wake-on-press fires at once
	 * (sp1-midi AppStateMachine.cpp deep_sleep_run). Bounded; the timer feeds it inside
	 * the end deadline (end_main()).
	 */
	(void)gpio_pin_configure_dt(&fn_btn, GPIO_INPUT);
	int64_t end = k_uptime_get() + FN_RELEASE_MAX_MS;

	for (int stable = 0; stable < FN_RELEASE_STABLE_MS && k_uptime_get() < end;
	     stable += 10) {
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
	/* One WDT deadline for the whole sequence (hook, drivers, Function-release wait). */
	atomic_set(&end_by, (atomic_val_t)(k_uptime_get_32() + CONFIG_SPRL_HOOK_MAX_MS +
					   END_REST_MS +
					   (atomic_get(&end_req) == Z_SPRL_END_POWEROFF
						    ? FN_RELEASE_MAX_MS : 0)) | 1);
	if (atomic_get(&end_req) == Z_SPRL_END_POWEROFF) {
		sprl_poweroff();
	}
	if (atomic_get(&end_req) == Z_SPRL_END_RESTART) {
		sprl_restart();
	}
	if (atomic_get(&end_req) & Z_SPRL_END_BOOT) {
		sprl_boot_slot((uint32_t)atomic_get(&end_req) & 0xFFu);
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

/* ---- console boot line (CONFIG_SPRL_CONSOLE_BOOT, CONTRACTS §2d) ----
 * Polls the console's RX every CON_POLL_MS on the system workqueue (uart_poll_in: the CDC ACM
 * class, and native_sim's pty, both serve it without an IRQ callback) and drains it, so the
 * host's writes never stall. A valid line hands sprl_boot_slot() to the end thread and stops
 * the polling; it never blocks, the WDT timer keeps feeding.
 */
#ifdef CONFIG_SPRL_CONSOLE_BOOT
#include <zephyr/drivers/uart.h>
#include "concmd.h"

#define CON_POLL_MS 50
#define CON_MAX     256 /* bytes per poll */

static struct z_sprl_con con_rx;

static void con_poll(struct k_work *w)
{
	const struct device *dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
	unsigned char ch;

	for (int i = 0; i < CON_MAX && uart_poll_in(dev, &ch) == 0; i++) {
		int slot = z_sprl_con_feed(&con_rx, (char)ch);

		if (slot >= 0) {
			end_request(Z_SPRL_END_BOOT | slot);
			return;
		}
	}
	k_work_schedule(k_work_delayable_from_work(w), K_MSEC(CON_POLL_MS));
}
static K_WORK_DELAYABLE_DEFINE(con_work, con_poll);

static int con_init(void)
{
	k_work_schedule(&con_work, K_MSEC(CON_POLL_MS));
	return 0;
}
SYS_INIT(con_init, APPLICATION, 99);
#endif

/* ---- buttons ---- */

/* Track keys come from adc_keys_track. The T1+T4 ladder level (1156 mV) is listed
 * under both track_1 and track_4 in the board dts, and Zephyr's adc-keys
 * driver presses every key sharing the closest threshold (input_adc_keys.c); a vol+ &
 * vol- level listed under both volume keys works the same way.
 * Exit: hold -> LEDs half (ack) -> all Track keys up -> sprl_exit(). Never reboots with 1+4
 * held: the TE bootloader's own scan would enter DFU. During the ack, pressing any other
 * key cancels (an instrument app's player holding 1+4 by accident keeps playing).
 * Restart (CONFIG_SPRL_RESTART_KEY): vol+ & vol- held -> countdown -> LEDs full -> both up
 * -> sprl_restart(). The state machine is gesture.c (host-tested); this runs it on the
 * system workqueue and draws its LEDs.
 */
#if defined(CONFIG_SPRL_EXIT_GESTURE) || defined(CONFIG_SPRL_RESTART_KEY)
#include "gesture.h"

#ifndef CONFIG_SPRL_EXIT_HOLD_MS
#define CONFIG_SPRL_EXIT_HOLD_MS 1200
#endif
#ifndef CONFIG_SPRL_RESTART_HOLD_MS
#define CONFIG_SPRL_RESTART_HOLD_MS 0
#endif

static struct k_spinlock gs_lock;
static struct z_sprl_gesture gs;
static int gs_drawn = Z_GS_LED_APP;

static void gesture_run(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(gesture_work, gesture_run);

static void gesture_draw(int leds_now)
{
	if (leds_now == gs_drawn) {
		return;
	}
	(void)k_mutex_lock(&led_lock, K_FOREVER);
	kit_leds = leds_now != Z_GS_LED_APP;
	k_mutex_unlock(&led_lock);
	for (size_t i = 0; i < ARRAY_SIZE(leds); i++) {
		uint32_t p = leds_now == Z_GS_LED_HALF ? leds[i].period / 2
			     : leds_now == Z_GS_LED_FULL ? leds[i].period : 0;

		(void)led_write(&leds[i], p, true);
	}
	if (leds_now == Z_GS_LED_HALF) {
		LOG_INF("Track1+Track4 held -> launcher on release");
	} else if (gs_drawn == Z_GS_LED_HALF && leds_now == Z_GS_LED_APP) {
		LOG_INF("exit canceled");
	}
	gs_drawn = leds_now;
}

static void gesture_run(struct k_work *w)
{
	uint32_t now = k_uptime_get_32();
	k_spinlock_key_t key = k_spin_lock(&gs_lock);

	ARG_UNUSED(w);
	z_sprl_gesture_tick(&gs, now);
	int leds_now = z_sprl_gesture_leds(&gs, now);
	int req = z_sprl_gesture_take(&gs);
	bool busy = z_sprl_gesture_busy(&gs);
	uint32_t next = z_sprl_gesture_next(&gs, now);

	k_spin_unlock(&gs_lock, key);
	if (req == Z_GS_REQ_NONE) {
		gesture_draw(leds_now); /* an exit / restart keeps its ack lit to the reboot */
	}
	gesture_feed(G_EXIT, busy); /* sprl_exit() feeds before its hook */
	if (req != Z_GS_REQ_NONE) {
		end_request(req == Z_GS_REQ_RESTART ? Z_SPRL_END_RESTART : Z_SPRL_END_EXIT);
	} else if (next != UINT32_MAX) {
		k_work_reschedule(&gesture_work, K_MSEC(MAX(next, 1u)));
	}
}

static int gesture_init(void)
{
	z_sprl_gesture_init(&gs, CONFIG_SPRL_EXIT_HOLD_MS,
			    IS_ENABLED(CONFIG_SPRL_RESTART_KEY) ? CONFIG_SPRL_RESTART_HOLD_MS : 0);
	return 0;
}
SYS_INIT(gesture_init, PRE_KERNEL_1, 0);

static void on_gesture_key(uint16_t code, int32_t value)
{
	int k = code >= INPUT_KEY_1 && code <= INPUT_KEY_4 ? code - INPUT_KEY_1
		: code == INPUT_KEY_VOLUMEUP                ? Z_GS_VOLUP
		: code == INPUT_KEY_VOLUMEDOWN              ? Z_GS_VOLDN
							    : Z_GS_OTHER;

	if (!IS_ENABLED(CONFIG_SPRL_EXIT_GESTURE) && k <= Z_GS_T4) {
		return;
	}
	k_spinlock_key_t key = k_spin_lock(&gs_lock);

	z_sprl_gesture_key(&gs, k_uptime_get_32(), k, value != 0);
	k_spin_unlock(&gs_lock, key);
	k_work_reschedule(&gesture_work, K_NO_WAIT);
}
#endif

void sprl_exit_enable(bool on)
{
#if defined(CONFIG_SPRL_EXIT_GESTURE)
	k_spinlock_key_t key = k_spin_lock(&gs_lock);

	z_sprl_gesture_exit_enable(&gs, k_uptime_get_32(), on);
	k_spin_unlock(&gs_lock, key);
	k_work_reschedule(&gesture_work, K_NO_WAIT);
#else
	ARG_UNUSED(on);
#endif
}

static void on_input(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);
	if (evt->type == HEARTBEAT_EV && evt->dev == NULL) {
		atomic_set(&live_at, (atomic_val_t)k_uptime_get_32());
		return;
	}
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
#if defined(CONFIG_SPRL_EXIT_GESTURE) || defined(CONFIG_SPRL_RESTART_KEY)
	if (evt->code != INPUT_KEY_POWER) {
		on_gesture_key(evt->code, evt->value);
	}
#endif
}
INPUT_CALLBACK_DEFINE(NULL, on_input, NULL);
