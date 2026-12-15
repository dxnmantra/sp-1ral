/*
 * sp1-sim bridge, firmware side (protocol: docs/CONTRACTS.md §7). Turns bridge input
 * lines into emulated ADC ladder levels, the Function GPIO, fader and battery levels,
 * and reports LED PWM changes. Lines are polled once per kernel tick.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/adc/adc_emul.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/input/input.h>
#include <zephyr/sys/printk.h>
#include "sprl_sim_bottom.h"

#define ADC_DEV DEVICE_DT_GET(DT_NODELABEL(adc))
#define TRK     DT_NODELABEL(adc_keys_track)
#define TRP     DT_NODELABEL(adc_keys_transport)

/* Ladder keys straight from the sp1 devicetree (the snippet copies sp1.dts). */
struct key {
	const char *name;
	uint8_t ch;
	uint8_t n;
	const uint16_t *mv;
};
#define KEY(name, ladder, child)                                                           \
	{name, DT_IO_CHANNELS_INPUT(ladder),                                               \
	 DT_PROP_LEN(DT_CHILD(ladder, child), press_thresholds_mv),                        \
	 (const uint16_t[])DT_PROP(DT_CHILD(ladder, child), press_thresholds_mv)}

static const struct key keys[] = {
	KEY("track_1", TRK, track_1),  KEY("track_2", TRK, track_2),
	KEY("track_3", TRK, track_3),  KEY("track_4", TRK, track_4),
	KEY("play", TRK, play_key),    KEY("rwd", TRP, rocker_rwd),
	KEY("fwd", TRP, rocker_fwd),   KEY("vol_down", TRP, volume_down),
	KEY("vol_up", TRP, volume_up),
};
static uint32_t down; /* bit i: keys[i] held */

static const struct gpio_dt_spec fn = GPIO_DT_SPEC_GET(DT_NODELABEL(button_fnc), gpios);
static bool fn_down;
static struct gpio_callback fn_cb;

/* gpio-emul drives an input high again when it is reconfigured with a pull-up
 * (gpio_emul.c pin_configure); a held button wins over the pull-up on the SP-1.
 */
static void fn_hold(const struct device *port, struct gpio_callback *cb, gpio_port_pins_t pins)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);
	if (fn_down && gpio_pin_get_raw(port, fn.pin) == 1) {
		(void)gpio_emul_input_set(port, fn.pin, 0);
	}
}

static int fn_hold_init(void)
{
	gpio_init_callback(&fn_cb, fn_hold, BIT(fn.pin));
	return gpio_add_callback(fn.port, &fn_cb);
}
SYS_INIT(fn_hold_init, POST_KERNEL, 99);
#define USER DT_PATH(zephyr_user)
static const uint8_t fader_ch[] = {
	DT_IO_CHANNELS_INPUT_BY_NAME(USER, fader1), DT_IO_CHANNELS_INPUT_BY_NAME(USER, fader2),
	DT_IO_CHANNELS_INPUT_BY_NAME(USER, fader3), DT_IO_CHANNELS_INPUT_BY_NAME(USER, fader4),
};
#define BATT_CH DT_IO_CHANNELS_INPUT_BY_NAME(USER, battery)

/* LED name = devicetree node name without "led_" (led_play_1 -> play_1). */
#define LED(n) {DEVICE_DT_GET(DT_PWMS_CTLR(n)), DT_PWMS_CHANNEL(n), DT_NODE_FULL_NAME(n) + 4},
static const struct {
	const struct device *dev;
	uint32_t ch;
	const char *name;
} leds[] = {DT_FOREACH_CHILD(DT_PATH(leds), LED)};

/* One output line: {"t":<k_uptime_get()>, + fields */
static void emit(const char *fmt, ...)
{
	char l[256];
	va_list ap;
	int n = snprintk(l, sizeof(l), "{\"t\":%lld,", (long long)k_uptime_get());

	va_start(ap, fmt);
	n += vsnprintk(l + n, sizeof(l) - n, fmt, ap);
	va_end(ap);
	if (n < (int)sizeof(l) - 1) {
		l[n++] = '\n';
		sprl_sim_bottom_send(l, n);
	}
}

void sprl_sim_pwm_changed(const struct device *dev, uint32_t channel, uint32_t period_cycles,
			  uint32_t pulse_cycles)
{
	for (size_t i = 0; i < ARRAY_SIZE(leds); i++) {
		if (leds[i].dev == dev && leds[i].ch == channel) {
			emit("\"led\":\"%s\",\"pulse\":%u,\"period\":%u}", leds[i].name,
			     pulse_cycles, period_cycles);
		}
	}
}

#ifdef CONFIG_INPUT
/* Every key event the firmware sees, as decoded by its input drivers. */
static void on_input(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);
	if (evt->type == INPUT_EV_KEY) {
		emit("\"input\":%u,\"v\":%d}", evt->code, evt->value);
	}
}
INPUT_CALLBACK_DEFINE(NULL, on_input, NULL);
#endif

/* ADC raw for a pin voltage: ceil so that adc_raw_to_millivolts() gives mv back. */
static int adc_mv(uint8_t ch, uint32_t mv)
{
	return adc_emul_const_raw_value_set(ADC_DEV, ch, DIV_ROUND_UP(mv * 4096u, 3300u));
}

static bool has_mv(const struct key *k, uint16_t mv)
{
	for (int i = 0; i < k->n; i++) {
		if (k->mv[i] == mv) {
			return true;
		}
	}
	return false;
}

/* Ladder level for the held keys `set` on channel ch: the threshold listed by exactly
 * those keys. -1 if the ladder has no such level.
 */
static int ladder(uint8_t ch, uint32_t set)
{
	if (!set) {
		return adc_mv(ch, 0);
	}
	for (size_t i = 0; i < ARRAY_SIZE(keys); i++) {
		for (int v = 0; (set & BIT(i)) && v < keys[i].n; v++) {
			uint32_t m = 0;

			for (size_t j = 0; j < ARRAY_SIZE(keys); j++) {
				if (keys[j].ch == ch && has_mv(&keys[j], keys[i].mv[v])) {
					m |= BIT(j);
				}
			}
			if (m == set) {
				return adc_mv(ch, keys[i].mv[v]);
			}
		}
	}
	return -1;
}

/* Value after "name": in a flat JSON object, or NULL. */
static const char *field(const char *l, const char *name)
{
	char q[24];
	const char *p;

	snprintk(q, sizeof(q), "\"%s\"", name);
	p = strstr(l, q);
	if (!p) {
		return NULL;
	}
	p += strlen(q);
	while (*p == ' ' || *p == ':') {
		p++;
	}
	return p;
}

static void key_input(const char *l, const char *name, size_t len)
{
	const char *d = field(l, "down");
	bool on = d && !strncmp(d, "true", 4);
	size_t i;

	if (!d) {
		emit("\"err\":\"bad\"}");
		return;
	}
	if (len == 2 && !strncmp(name, "fn", 2)) {
		fn_down = on;
		(void)gpio_emul_input_set(fn.port, fn.pin, on ? 0 : 1); /* active low */
		return;
	}
	for (i = 0; i < ARRAY_SIZE(keys); i++) {
		if (strlen(keys[i].name) == len && !strncmp(keys[i].name, name, len)) {
			break;
		}
	}
	if (i == ARRAY_SIZE(keys)) {
		emit("\"err\":\"key\"}");
		return;
	}

	uint32_t want = on ? down | BIT(i) : down & ~BIT(i);
	uint32_t set = 0;

	for (size_t j = 0; j < ARRAY_SIZE(keys); j++) {
		set |= keys[j].ch == keys[i].ch ? want & BIT(j) : 0;
	}
	if (ladder(keys[i].ch, set) == 0) {
		down = want;
		return;
	}
	/* {"err":"combo","keys":[...]}: the ladder has no level for this set; not applied */
	char ks[128];
	int n = 0;

	for (size_t j = 0; j < ARRAY_SIZE(keys); j++) {
		if (set & BIT(j)) {
			n += snprintk(ks + n, sizeof(ks) - n, "%s\"%s\"", n ? "," : "",
				      keys[j].name);
		}
	}
	emit("\"err\":\"combo\",\"keys\":[%s]}", ks);
}

static void apply(const char *l)
{
	const char *v;

	if (!strchr(l, '"')) {
		return; /* {}: no-op (e.g. the first line after --sprl-wait) */
	}
	if ((v = field(l, "key")) && *v == '"') {
		const char *e = strchr(v + 1, '"');

		if (e) {
			key_input(l, v + 1, e - v - 1);
			return;
		}
	} else if ((v = field(l, "fader"))) {
		long f = strtol(v, NULL, 10);
		const char *x = field(l, "v");

		if (f >= 1 && f <= 4 && x) {
			double d = CLAMP(strtod(x, NULL), 0.0, 1.0);

			(void)adc_emul_const_raw_value_set(ADC_DEV, fader_ch[f - 1],
							   (uint32_t)(d * 4080 + 0.5));
			return;
		}
	} else if ((v = field(l, "batt_mv"))) {
		(void)adc_mv(BATT_CH, (uint32_t)CLAMP(strtol(v, NULL, 10), 0, 3300));
		return;
	}
	emit("\"err\":\"bad\"}");
}

/* Lines with "at" in the future wait here, applied in arrival order once due. */
#define PEND_MAX  32
#define LINE_MAX_ 120
static struct {
	int64_t at;
	char line[LINE_MAX_];
} pend[PEND_MAX];
static int npend;

static void take(const char *l)
{
	const char *a = field(l, "at");
	int64_t at = a ? strtoll(a, NULL, 10) : 0;

	if (at <= k_uptime_get()) {
		apply(l);
	} else if (npend == PEND_MAX || strlen(l) >= LINE_MAX_) {
		emit("\"err\":\"full\"}");
	} else {
		pend[npend].at = at;
		strcpy(pend[npend++].line, l);
	}
}

static void run_due(void)
{
	int64_t now = k_uptime_get();
	int k = 0;

	for (int i = 0; i < npend; i++) {
		if (pend[i].at <= now) {
			apply(pend[i].line);
		} else {
			pend[k++] = pend[i];
		}
	}
	npend = k;
}

static void bridge_main(void *p1, void *p2, void *p3)
{
	static char rx[512];
	static size_t n;
	static bool skip; /* rest of an over-long line: discarded up to its '\n' */
	char *nl;
	long r;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);
	for (;;) {
		run_due(); /* queued lines first: they arrived before anything read below */
		while ((r = sprl_sim_bottom_recv(rx + n, sizeof(rx) - 1 - n)) != 0) {
			if (r < 0) { /* new client: the old one's partial line is gone */
				n = 0;
				skip = false;
				continue;
			}
			n += r;
			while ((nl = memchr(rx, '\n', n))) {
				*nl = '\0';
				if (!skip) {
					take(rx);
				}
				skip = false;
				n -= nl + 1 - rx;
				memmove(rx, nl + 1, n);
			}
			if (n == sizeof(rx) - 1) {
				if (!skip) {
					emit("\"err\":\"long\"}");
				}
				skip = true;
				n = 0;
			}
		}
		k_sleep(K_TICKS(1)); /* ponytail: tick polling; a host IRQ if latency matters */
	}
}
K_THREAD_DEFINE(sprl_sim_bridge, 2048, bridge_main, NULL, NULL, NULL, K_PRIO_PREEMPT(0), 0, 0);
