/*
 * sp-1ral engine: runs a mod (Lua 5.4 text + data, docs/CONTRACTS.md §9) inside the safety
 * kit. Mods are trusted content (lmod.c says why). Storage is sim-only: on sp1 the
 * engine finds no mods and shows an empty menu.
 *
 * Loop, every 10 ms: input events, due timers, LED fades, store flush, WDT feed. The kit's
 * timer feeds the WDT only while the system workqueue/input heartbeat and this loop's
 * channel (sprl_wdt_feed(), CONFIG_SPRL_WDT_APP_FEED) are alive: a VM stuck in C ends in a
 * WDT reset. A mod that errors or overruns a budget is stopped and the engine
 * shows its menu; it never reboots for a mod error. The slot of a running mod is recorded
 * before it starts, so after a reset (WDT, fault, power loss) that mod is not autostarted.
 *
 * Menu: Track k LED dim = a mod in slot k-1; Play 4 dim = a mod faulted. Press and release
 * Track k alone to start that slot.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/crc.h>
#include <sprl/sprl.h>
#include "engine.h"
#include "lua.h"
#ifdef CONFIG_SPRL_EMMC_WRITE
#include <sprl/emmc.h>
#endif

LOG_MODULE_REGISTER(engine, LOG_LEVEL_INF);

#define TICK_MS        10
#define FEED_MS        1000 /* TE bootloader WDT ~5 s (docs/SAFETY.md) */
#define STORE_FLUSH_MS 1000 /* store write-rate cap */
#define MOD_SLOTS      15
#define NONE           0xFF
#define MENU_DUTY      0.25f

BUILD_ASSERT(sizeof(struct sprl_mod_hdr) == 96, "CONTRACTS §9 header is 96 bytes");

/* ---- LEDs ---- */

#define LED(n) PWM_DT_SPEC_GET(DT_NODELABEL(n))
static const struct pwm_dt_spec leds[ENGINE_LEDS] = {
	LED(led_track_1), LED(led_track_2), LED(led_track_3), LED(led_track_4),
	LED(led_play_1),  LED(led_play_2),  LED(led_play_3),  LED(led_play_4),
};
static struct {
	float duty, target, step;
	uint16_t left; /* fade ticks */
	uint32_t pulse;
} led_st[ENGINE_LEDS];

void engine_led(int i, float duty, uint32_t ms)
{
	uint32_t n = ms / TICK_MS;

	duty = duty > 0.0f ? MIN(duty, 1.0f) : 0.0f; /* NaN -> 0 */
	led_st[i].target = duty;
	led_st[i].left = n;
	if (n) {
		led_st[i].step = (duty - led_st[i].duty) / n;
	} else {
		led_st[i].duty = duty;
	}
}

static void leds_tick(void)
{
	for (int i = 0; i < ENGINE_LEDS; i++) {
		uint32_t pulse;

		if (led_st[i].left) {
			led_st[i].duty = --led_st[i].left ? led_st[i].duty + led_st[i].step
							  : led_st[i].target;
		}
		pulse = (uint32_t)(leds[i].period * led_st[i].duty + 0.5f);
		if (pulse != led_st[i].pulse) {
			led_st[i].pulse = pulse;
			(void)sprl_led_set(&leds[i], pulse);
		}
	}
}

/* The kit's Track1+Track4 exit gesture writes every LED itself (the ack, and all off when
 * the exit is canceled), behind this cache. Once every Track key is up after that combo,
 * rewrite them all.
 */
static void leds_resync_after_combo(uint8_t key, bool down)
{
	static uint8_t held;
	static bool combo;

	if (key > 3) {
		return;
	}
	WRITE_BIT(held, key, down);
	combo |= (held & (BIT(0) | BIT(3))) == (BIT(0) | BIT(3));
	if (!held && combo) {
		combo = false;
		for (int i = 0; i < ENGINE_LEDS; i++) {
			led_st[i].pulse = UINT32_MAX;
		}
	}
}

static void leds_all(float duty)
{
	for (int i = 0; i < ENGINE_LEDS; i++) {
		engine_led(i, duty, 0);
	}
}

/* ---- faders: zephyr,user io-channels (sp1.dts, sp1-sim overlay) ---- */

static const struct adc_dt_spec faders[] = {
	ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), fader1),
	ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), fader2),
	ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), fader3),
	ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), fader4),
};

float engine_fader(int i)
{
	int16_t raw = 0;
	struct adc_sequence seq = {.buffer = &raw, .buffer_size = sizeof(raw)};

	if (adc_sequence_init_dt(&faders[i], &seq) || adc_read_dt(&faders[i], &seq)) {
		return -1.0f;
	}
	/* 4080 = full scale (sp1.dts fader analog-axis in-max) */
	return CLAMP(raw / 4080.0f, 0.0f, 1.0f);
}

/* ---- input: the kit keeps its own callback (Track1+4 exit, 3 s Function power-off) ---- */

const char *const engine_key_name[ENGINE_KEYS + 1] = {
	"track_1", "track_2", "track_3", "track_4", "play", "fn", NULL,
};
static const uint16_t key_code[ENGINE_KEYS] = {
	INPUT_KEY_1, INPUT_KEY_2, INPUT_KEY_3, INPUT_KEY_4, INPUT_KEY_PLAY, INPUT_KEY_MENU,
};

struct key_ev {
	uint8_t key, down;
};
K_MSGQ_DEFINE(key_q, sizeof(struct key_ev), 16, 1);

static void on_input(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);
	if (evt->type != INPUT_EV_KEY) {
		return;
	}
	for (uint8_t k = 0; k < ENGINE_KEYS; k++) {
		if (evt->code == key_code[k]) {
			struct key_ev e = {k, evt->value != 0};

			(void)k_msgq_put(&key_q, &e, K_NO_WAIT);
		}
	}
}
INPUT_CALLBACK_DEFINE(NULL, on_input, NULL);

/* ---- storage: sim eMMC only (CONTRACTS §9) ---- */

static uint16_t valid;              /* slots with a good header */
static uint32_t slot_crc[MOD_SLOTS]; /* their header crc32: identifies the mod */
static struct sprl_mod_hdr hdr;     /* of the running mod */

struct state {
	char magic[8];
	uint8_t running; /* slot started and not ended cleanly, or NONE */
	uint8_t faulted; /* slot whose mod faulted, or NONE */
	uint8_t pad[2];
	uint32_t running_crc, faulted_crc;
	uint32_t crc; /* crc32 of the bytes before it */
} __packed;
static struct state st = {.running = NONE, .faulted = NONE};

static __maybe_unused bool hdr_ok(const struct sprl_mod_hdr *h)
{
	return !memcmp(h->magic, MOD_MAGIC, 8) && h->api == MOD_API &&
	       h->hdr_size == sizeof(*h) && !(h->perms & ~PERM_ALL) && !h->reserved &&
	       h->manifest_len < h->body_len && h->body_len <= MOD_MAX - sizeof(*h) &&
	       !h->name[sizeof(h->name) - 1] &&
	       crc32_ieee((const uint8_t *)h, offsetof(struct sprl_mod_hdr, hdr_crc)) == h->hdr_crc;
}

#ifdef CONFIG_SPRL_EMMC_WRITE
#define LIB_BLOCKS  (64u * 1024 * 1024 / SPRL_EMMC_BLOCK) /* CONTRACTS §4 */
#define AREA_BLOCKS (16u * 1024 * 1024 / SPRL_EMMC_BLOCK) /* CONTRACTS §9 */
#define SLOT_BLOCKS (1024u * 1024 / SPRL_EMMC_BLOCK)

struct kv {
	char key[KV_KEY];
	uint8_t type; /* 0 empty, 1 integer (val = le32), 2 string */
	uint8_t len;
	char val[KV_STR];
} __packed;
struct kv_block {
	char magic[8];
	uint32_t crc; /* of kv[] */
	uint32_t pad;
	struct kv kv[15];
} __packed;
BUILD_ASSERT(sizeof(struct kv_block) <= SPRL_EMMC_BLOCK);

static K_MUTEX_DEFINE(io_lock); /* emmc.h has one caller at a time; exit hooks run elsewhere */
#define IO_LOCK()   k_mutex_lock(&io_lock, K_FOREVER)
#define IO_UNLOCK() k_mutex_unlock(&io_lock)
static uint32_t area;          /* first block: lib_start - 16 MiB */
static uint8_t blk[SPRL_EMMC_BLOCK] __aligned(4);
static struct kv_block kvb;
static int kv_slot = -1;
static bool kv_dirty;
static int64_t kv_flushed;

static void state_write(void)
{
	memcpy(st.magic, "SPRLENG1", 8);
	st.crc = crc32_ieee((const uint8_t *)&st, offsetof(struct state, crc));
	memset(blk, 0, sizeof(blk));
	memcpy(blk, &st, sizeof(st));
	if (sprl_emmc_write(area, blk, 1)) {
		LOG_ERR("state write failed");
	}
}

static void kv_flush(void)
{
	if (kv_slot < 0 || !kv_dirty) {
		return;
	}
	memcpy(kvb.magic, "SPRLKV1", 8);
	kvb.crc = crc32_ieee((const uint8_t *)kvb.kv, sizeof(kvb.kv));
	memset(blk, 0, sizeof(blk));
	memcpy(blk, &kvb, sizeof(kvb));
	if (sprl_emmc_write(area + 1 + kv_slot, blk, 1)) {
		LOG_ERR("store write failed");
	}
	kv_dirty = false;
	kv_flushed = k_uptime_get();
}

static void kv_load(int slot)
{
	kv_slot = slot;
	kv_dirty = false;
	if (sprl_emmc_read(area + 1 + slot, blk, 1) == 0) {
		memcpy(&kvb, blk, sizeof(kvb));
	}
	if (memcmp(kvb.magic, "SPRLKV1", 8) ||
	    kvb.crc != crc32_ieee((const uint8_t *)kvb.kv, sizeof(kvb.kv))) {
		memset(&kvb, 0, sizeof(kvb));
	}
}

static struct kv *kv_find(const char *key)
{
	for (int i = 0; i < ARRAY_SIZE(kvb.kv); i++) {
		if (kvb.kv[i].type && !strncmp(kvb.kv[i].key, key, KV_KEY)) {
			return &kvb.kv[i];
		}
	}
	return NULL;
}

int engine_store_get(const char *key, int32_t *i, char *s, size_t *len)
{
	struct kv *e = kv_find(key);

	if (!e) {
		return -ENOENT;
	}
	if (e->type == 1) {
		memcpy(i, e->val, sizeof(*i));
		return 0;
	}
	*len = MIN(e->len, KV_STR);
	memcpy(s, e->val, *len);
	return 1;
}

static int store_put(const char *key, int type, int32_t i, const char *s, size_t len)
{
	struct kv *e = kv_find(key);

	if (type < 0) {
		if (e) {
			memset(e, 0, sizeof(*e));
			kv_dirty = true;
		}
		return 0;
	}
	for (int k = 0; !e && k < ARRAY_SIZE(kvb.kv); k++) {
		if (!kvb.kv[k].type) {
			e = &kvb.kv[k];
		}
	}
	if (!e) {
		return -ENOSPC;
	}
	memset(e, 0, sizeof(*e));
	strncpy(e->key, key, KV_KEY - 1);
	e->type = type ? 2 : 1;
	if (type) {
		e->len = len;
		memcpy(e->val, s, len);
	} else {
		memcpy(e->val, &i, sizeof(i));
	}
	kv_dirty = true;
	return 0;
}

int engine_store_put(const char *key, int type, int32_t i, const char *s, size_t len)
{
	int rc;

	IO_LOCK(); /* the exit hooks flush from the kit's thread */
	rc = store_put(key, type, i, s, len);
	IO_UNLOCK();
	return rc;
}

static void storage_init(void)
{
	uint32_t blocks;
	struct state s;

	if (sprl_emmc_init(&blocks) || blocks < LIB_BLOCKS + AREA_BLOCKS) {
		LOG_ERR("no eMMC: no mods");
		return;
	}
	area = blocks - LIB_BLOCKS - AREA_BLOCKS;
	/* The engine writes only its state block and the 15 store blocks. */
	(void)sprl_emmc_set_write_window(area, 1 + MOD_SLOTS);
	if (sprl_emmc_read(area, blk, 1) == 0) {
		memcpy(&s, blk, sizeof(s));
		if (!memcmp(s.magic, "SPRLENG1", 8) &&
		    s.crc == crc32_ieee((const uint8_t *)&s, offsetof(struct state, crc))) {
			st = s;
		}
	}
	for (int i = 0; i < MOD_SLOTS; i++) {
		if (sprl_emmc_read(area + (i + 1) * SLOT_BLOCKS, blk, 1) == 0 &&
		    hdr_ok((const struct sprl_mod_hdr *)blk)) {
			valid |= BIT(i);
			slot_crc[i] = ((const struct sprl_mod_hdr *)blk)->hdr_crc;
		}
	}
}

/* Read slot's file into the Lua heap; NULL on error. */
static void *slot_read(int slot)
{
	uint8_t *buf;

	if (sprl_emmc_read(area + (slot + 1) * SLOT_BLOCKS, blk, 1) ||
	    !hdr_ok((const struct sprl_mod_hdr *)blk)) {
		return NULL;
	}
	memcpy(&hdr, blk, sizeof(hdr));
	size_t n = ROUND_UP(sizeof(hdr) + hdr.body_len, SPRL_EMMC_BLOCK);

	buf = mod_prepare(n);
	if (!buf || sprl_emmc_read(area + (slot + 1) * SLOT_BLOCKS, buf, n / SPRL_EMMC_BLOCK) ||
	    memcmp(buf, &hdr, sizeof(hdr)) ||
	    crc32_ieee(buf + sizeof(hdr), hdr.body_len) != hdr.body_crc) {
		return NULL;
	}
	return buf;
}

/* Mod ends with the unit (exit gesture, power-off): a clean end. */
static void clean_end(void)
{
	IO_LOCK();
	kv_flush();
	if (st.running != NONE) {
		st.running = NONE;
		state_write();
	}
	IO_UNLOCK();
}

#else  /* no storage (sp1): one built-in mod in slot 0, no store, no autostart */
static const uint8_t builtin[] = {
#include "builtin_mod.inc"
};

int engine_store_get(const char *key, int32_t *i, char *s, size_t *len)
{
	return -ENOTSUP;
}

int engine_store_put(const char *key, int type, int32_t i, const char *s, size_t len)
{
	return -ENOTSUP;
}

static void storage_init(void)
{
	const struct sprl_mod_hdr *h = (const struct sprl_mod_hdr *)builtin;

	if (hdr_ok(h) && sizeof(builtin) == sizeof(*h) + h->body_len) {
		valid = BIT(0);
		slot_crc[0] = h->hdr_crc;
	}
	LOG_INF("no mod storage on this build: built-in mod in slot 0 (Track 1 in the menu)");
}

static void *slot_read(int slot)
{
	void *buf = mod_prepare(sizeof(builtin));

	ARG_UNUSED(slot);
	memcpy(&hdr, builtin, sizeof(hdr));
	if (buf) {
		memcpy(buf, builtin, sizeof(builtin));
	}
	return buf;
}

static void state_write(void)
{
}

static void kv_load(int slot)
{
	ARG_UNUSED(slot);
}

static void kv_flush(void)
{
}

static void clean_end(void)
{
}

#define IO_LOCK()
#define IO_UNLOCK()
#endif

void sprl_on_exit(void)
{
	clean_end();
}

void sprl_on_poweroff(void)
{
	clean_end();
}

/* ---- engine ---- */

static int running = -1; /* slot of the running mod, -1 = menu */

static void menu(void)
{
	running = -1;
	leds_all(0.0f);
	for (int i = 0; i < 4; i++) {
		engine_led(i, valid & BIT(i) ? MENU_DUTY : 0.0f, 0);
	}
	engine_led(7, st.faulted != NONE ? MENU_DUTY : 0.0f, 0);
}

static void fail(void)
{
	LOG_ERR("mod '%s' (slot %d) stopped: %s", hdr.name, running, mod_error());
	mod_stop();
	LOG_INF("heap peak %u B", (unsigned int)mod_heap_peak());
	IO_LOCK();
	kv_flush();
	st.faulted = running;
	st.faulted_crc = slot_crc[running];
	st.running = NONE;
	state_write();
	IO_UNLOCK();
	menu();
}

static void start(int slot)
{
	void *file;

	leds_all(0.0f);
	IO_LOCK();
	file = slot_read(slot);
	if (file) {
		st.running = slot;
		st.running_crc = slot_crc[slot];
		if (st.faulted == slot) {
			st.faulted = NONE; /* started by hand: forgiven */
		}
		state_write();
		kv_load(slot);
	}
	IO_UNLOCK();
	running = slot;
	if (!file) {
		LOG_ERR("slot %d: unreadable or corrupt mod", slot);
		menu();
		return;
	}
	LOG_INF("mod '%s' (slot %d) starting", hdr.name, slot);
	if (mod_start(file)) {
		fail();
	}
}

static void menu_key(const struct key_ev *e)
{
	static uint8_t pressed, held; /* Track keys since all were up / now down */

	if (e->key > 3) {
		return;
	}
	WRITE_BIT(held, e->key, e->down);
	pressed |= held;
	if (!held) {
		/* exactly one Track key pressed and released alone (not the 1+4 exit combo) */
		int k = pressed && !(pressed & (pressed - 1)) ? __builtin_ctz(pressed) : -1;

		pressed = 0;
		if (k >= 0 && (valid & BIT(k))) {
			start(k);
		}
	}
}

int main(void)
{
	int64_t fed = 0;
	int first;

	for (int i = 0; i < ARRAY_SIZE(faders); i++) {
		(void)adc_channel_setup_dt(&faders[i]);
	}
	storage_init();
	LOG_INF("engine: %s, mods in slots 0x%04x", LUA_RELEASE, valid);
	if (st.running != NONE) {
		LOG_WRN("mod in slot %u did not end cleanly: marked faulted", st.running);
		IO_LOCK();
		st.faulted = st.running;
		st.faulted_crc = st.running_crc;
		st.running = NONE;
		state_write();
		IO_UNLOCK();
	}
	/* Autostart the lowest slot, only where a fault can be remembered. */
	first = valid && IS_ENABLED(CONFIG_SPRL_EMMC_WRITE) ? __builtin_ctz(valid) : -1;
	if (first >= 0 && st.faulted == first && st.faulted_crc == slot_crc[first]) {
		LOG_WRN("not autostarting slot %d: it faulted last time", first);
		first = -1;
	}
	if (first >= 0) {
		start(first);
	} else {
		menu();
	}

	for (int64_t next = k_uptime_get();;) {
		int64_t now = k_uptime_get();
		struct key_ev e;

		mod_begin_tick();
		while (k_msgq_get(&key_q, &e, K_NO_WAIT) == 0) {
			leds_resync_after_combo(e.key, e.down);
			if (running < 0) {
				menu_key(&e);
			} else if (mod_input(e.key, e.down)) {
				fail();
			}
		}
		if (running >= 0 && mod_timers(now)) {
			fail();
		}
		leds_tick();
#ifdef CONFIG_SPRL_EMMC_WRITE
		if (kv_dirty && now - kv_flushed >= STORE_FLUSH_MS) {
			IO_LOCK();
			kv_flush();
			IO_UNLOCK();
		}
#endif
		if (now - fed >= FEED_MS) {
			sprl_wdt_feed();
			fed = now;
		}
		/* absolute: k_msleep(10) would sleep 2 ticks (it rounds up) */
		next = MAX(next + TICK_MS, k_uptime_get());
		k_sleep(K_TIMEOUT_ABS_MS(next));
	}
	return 0;
}
