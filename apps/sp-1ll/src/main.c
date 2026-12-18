/*
 * sp-1ll: a 4-stem song player. This file is the SP-1 / native_sim side of the portable
 * engine (engine/engine.h): the audio thread (I2S to the codecs, or the sim's audio sink),
 * the eMMC owner thread (answers the engine's block reads, read only), the control scan
 * (faders with the rail freeze and the rocker's sag correction, LEDs) and the key events.
 * Phase 3: the catalog's songs as the set list, the first one loaded.
 *
 * Threads, highest first: the kit's own (cooperative); audio (main, preempt 0); control
 * (the system workqueue, preempt 2, which also runs adc-keys); eMMC (preempt 3). Each has a
 * WDT channel: audio 0.5 s, control 1 s, eMMC 2 s.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <sprl/emmc.h>
#include <sprl/song.h>
#include <sprl/sprl.h>
#include "engine.h"

#ifdef CONFIG_ARCH_POSIX
#include <sprl/sim.h>
#else
#include <soc.h>
#include <zephyr/drivers/i2s.h>
#include "codecs.h"
#endif

#define BLOCK_BYTES   (ENG_BLOCK * 4)
#define TICK_MS       8    /* fader scan */
#define FLUSH_MS      50   /* a sub-deadband change is sent after this */
#define SETTLE_TICKS  3    /* fader rail settles after the last ladder key is up */
#define FADER_MAX_RAW 3701 /* full travel at gain 1/6 (measured by sp66 / Wakes) */
#define STALL_MS      500
#define RATE_EVERY_MS 1000

static struct eng eng;
static struct k_spinlock in_lock; /* eng_post_input has two producers: keys, control */
static atomic_t held;             /* enum eng_key bits, from key events */
static atomic_t stopping, want_off;
static K_SEM_DEFINE(audio_down, 0, 1);
static K_SEM_DEFINE(emmc_down, 0, 1);
static K_SEM_DEFINE(rd_go, 0, 1);
static struct {
	uint32_t lba, n;
	uint8_t *dst;
} rq;
static uint32_t song_lo, song_hi; /* the song data: every read stays inside */
static int ch_audio = -1, ch_ctrl = -1, ch_emmc = -1;

/* Read over SWD or from the emulator; not an interface. */
volatile struct {
	uint32_t blocks, peak_cycles, over_budget, write_errors, reads, read_errors, rate;
	int status, song;
} sp1ll_diag = {.song = -1};

#define LED(node) PWM_DT_SPEC_GET(DT_NODELABEL(node))
static const struct pwm_dt_spec leds[8] = {
	LED(led_track_1), LED(led_track_2), LED(led_track_3), LED(led_track_4),
	LED(led_play_1),  LED(led_play_2),  LED(led_play_3),  LED(led_play_4),
};

#define FADER(name) ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), name)
static const struct adc_dt_spec faders[4] = {
	FADER(fader1), FADER(fader2), FADER(fader3), FADER(fader4),
};

static void post_in(struct eng_ev ev)
{
	k_spinlock_key_t k = k_spin_lock(&in_lock);

	(void)eng_post_input(&eng, ev);
	k_spin_unlock(&in_lock, k);
}

/* ---- port ---- */

static void port_read(void *ctx, uint32_t lba, uint32_t n, uint8_t *dst)
{
	ARG_UNUSED(ctx);
	rq.lba = lba;
	rq.n = n;
	rq.dst = dst;
	k_sem_give(&rd_go);
}

static void port_playing(void *ctx, bool on)
{
	ARG_UNUSED(ctx);
	sprl_exit_enable(!on); /* Track1+4 never exits while playing */
}

static void port_poweroff(void *ctx)
{
	ARG_UNUSED(ctx);
	atomic_set(&want_off, 1); /* the control scan calls sprl_poweroff() */
}

/* ---- keys ---- */

static void on_key(struct input_event *evt, void *user)
{
	ARG_UNUSED(user);
	int k;

	if (evt->type != INPUT_EV_KEY) {
		return;
	}
	switch (evt->code) {
	case INPUT_KEY_1: k = ENG_T1; break;
	case INPUT_KEY_2: k = ENG_T2; break;
	case INPUT_KEY_3: k = ENG_T3; break;
	case INPUT_KEY_4: k = ENG_T4; break;
	case INPUT_KEY_PLAY: k = ENG_PLAY; break;
	case INPUT_KEY_BACK: k = ENG_RWD; break;
	case INPUT_KEY_FASTFORWARD: k = ENG_FWD; break;
	case INPUT_KEY_VOLUMEDOWN: k = ENG_VDN; break;
	case INPUT_KEY_VOLUMEUP: k = ENG_VUP; break;
	case INPUT_KEY_MENU: k = ENG_FN; break; /* Function (gpio-keys) */
	default: return;
	}
	if (evt->value) {
		atomic_set_bit(&held, k);
	} else {
		atomic_clear_bit(&held, k);
	}
	post_in((struct eng_ev){.type = ENG_EV_KEY, .a = (uint8_t)k, .v = evt->value != 0});
}
INPUT_CALLBACK_DEFINE(NULL, on_key, NULL);

/* ---- control scan: faders, LEDs (system workqueue, with adc-keys: one SAADC user) ---- */

/* Ladder keys load the fader rail: no fader reads while one is down, and a short settle
 * after. The rocker alone is the exception (mix-in faders): its sag is a gain, undone with
 * Wakes' model true = loaded x (1 + K x X), X = r / (A - r) the ladder load of rwd / fwd
 * (apps/wakes/src/sp1_controls.c: K 0.0178 from the measured Play load, A 3604, fwd 1216,
 * rwd 403). A scan the held keys change during is dropped.
 */
#define LADDER_KEYS (BIT(ENG_T1) | BIT(ENG_T2) | BIT(ENG_T3) | BIT(ENG_T4) | BIT(ENG_PLAY) | \
		     BIT(ENG_RWD) | BIT(ENG_FWD) | BIT(ENG_VDN) | BIT(ENG_VUP))
#define SAG_K         0.0178f
#define SAG_GAIN(r)   (1.0f + SAG_K * (r) / (3604.0f - (r)))

static float rail_gain(atomic_val_t keys)
{
	if (!IS_ENABLED(CONFIG_SP1LL_ROCKER_FADERS)) {
		return keys ? 0.0f : 1.0f;
	}
	return !keys ? 1.0f
	       : keys == BIT(ENG_FWD) ? SAG_GAIN(1216.0f)
	       : keys == BIT(ENG_RWD) ? SAG_GAIN(403.0f)
				      : 0.0f; /* 0: not readable */
}

static void scan(struct k_work *w)
{
	static bool setup;
	static uint8_t settle;
	static uint16_t sent[4] = {0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF};
	static int64_t sent_at[4];
	static uint16_t shown[8] = {0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF};
	static unsigned n;
	int64_t now = k_uptime_get();

	sprl_wdt_channel_feed(ch_ctrl);
	if (atomic_get(&want_off) && !atomic_get(&stopping)) {
		sprl_poweroff();
	}
	for (int i = 0; !setup && i < 4; i++) { /* retried: adc-keys may be mid-conversion */
		if (adc_channel_setup_dt(&faders[i])) {
			break;
		}
		setup = i == 3;
	}
	static atomic_val_t was;
	atomic_val_t keys = atomic_get(&held) & LADDER_KEYS;
	float gain = rail_gain(keys);
	int16_t raws[4];
	bool got[4] = {false};

	settle = keys != was || gain == 0.0f ? 0 : MIN(settle + 1, SETTLE_TICKS);
	was = keys;
	for (int i = 0; setup && settle == SETTLE_TICKS && i < 4; i++) {
		struct adc_sequence seq = {.buffer = &raws[i], .buffer_size = sizeof(raws[i])};

		raws[i] = 0;
		got[i] = !adc_sequence_init_dt(&faders[i], &seq) && !adc_read_dt(&faders[i], &seq);
	}
	if ((atomic_get(&held) & LADDER_KEYS) != keys) { /* a key moved mid-scan */
		settle = 0;
	}
	for (int i = 0; settle == SETTLE_TICKS && i < 4; i++) {
		if (!got[i]) {
			continue;
		}
		int raw = MIN(MAX((int)((float)raws[i] * gain + 0.5f), 0), FADER_MAX_RAW);
		uint16_t v = (uint16_t)(raw * 1023 / FADER_MAX_RAW);
		int d = (int)v - (int)sent[i];

		if (sent[i] == 0xFFFF || d >= 2 || d <= -2 ||
		    (d != 0 && now - sent_at[i] >= FLUSH_MS)) {
			sent[i] = v;
			sent_at[i] = now;
			post_in((struct eng_ev){.type = ENG_EV_FADER, .a = (uint8_t)i, .v = v});
		}
	}
	for (int i = 0; i < 8; i++) {
		uint16_t d = eng.led[i];

		if (d != shown[i] && sprl_led_set(&leds[i], leds[i].period / 1023u * d) == 0) {
			shown[i] = d; /* -EBUSY while the kit draws: try again next tick */
		}
	}
#ifndef CONFIG_ARCH_POSIX
	if (++n % 4 == 0) {
		sp1_codecs_poll_jack(); /* speaker / headphones */
	}
#else
	ARG_UNUSED(n);
#endif
	if (!atomic_get(&stopping)) {
		k_work_schedule(k_work_delayable_from_work(w), K_MSEC(TICK_MS));
	}
}
static K_WORK_DELAYABLE_DEFINE(scan_work, scan);

/* ---- eMMC owner: the engine's reads, one in flight ---- */

static void emmc_main(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	uint32_t blocks = 0, rate = 0;
	int64_t busy_us = 0, since = k_uptime_get();

	while (!atomic_get(&stopping)) {
		sprl_wdt_channel_feed(ch_emmc);
		if (k_sem_take(&rd_go, K_MSEC(250))) {
			continue;
		}
		int ok = sprl_song_inside(song_lo, song_hi, rq.lba, rq.n);
		uint32_t t0 = k_cycle_get_32();

		ok = ok && sprl_emmc_read(rq.lba, rq.dst, rq.n) == 0;
		busy_us += k_cyc_to_us_floor64(k_cycle_get_32() - t0);
		blocks += rq.n;
		sp1ll_diag.reads++;
		sp1ll_diag.read_errors += !ok;
		(void)eng_post_io(&eng, (struct eng_ev){.type = ENG_EV_READ, .v = (uint16_t)ok});
		if (k_uptime_get() - since >= RATE_EVERY_MS && busy_us > 0) {
			/* capacity = blocks per busy second, smoothed (EWMA 1/4) */
			uint32_t r = (uint32_t)MIN((int64_t)blocks * 1000000 / busy_us, 60000);

			rate = rate ? (3 * rate + r) / 4 : r;
			sp1ll_diag.rate = rate;
			(void)eng_post_io(&eng, (struct eng_ev){.type = ENG_EV_RATE, .v = (uint16_t)rate});
			blocks = 0;
			busy_us = 0;
			since = k_uptime_get();
		}
	}
	sprl_emmc_off();
	k_sem_give(&emmc_down);
}
K_THREAD_DEFINE(emmc_tid, 2048, emmc_main, NULL, NULL, NULL, K_PRIO_PREEMPT(3), 0,
		SYS_FOREVER_MS);

/* The set list: every playable song in the newer valid catalog copy, in catalog order (not
 * the jam pool, the set record or hidden); the first whose header passes is loaded. Returns
 * its index in the list, or -1 (no card, no region, no song).
 */
static struct eng_item items[SPRL_CAT_MAX];
static uint16_t nitems;

static int find_songs(struct eng_song *s)
{
	static uint8_t b[512];
	uint32_t cap = 0, end, seq = 0;
	int active = -1, count = 0, first = -1;

	if (sprl_emmc_init(&cap) || !(end = sprl_song_data_end(cap))) {
		return -1;
	}
	song_lo = SPRL_SONG_DATA; /* every read stays inside the song data */
	song_hi = end;
	for (int c = 0; c < 2; c++) {
		uint32_t base = SPRL_SONG_CAT + c * SPRL_SONG_CAT_COPY, crc = 0xFFFFFFFFu;
		struct sprl_cat_hdr h;

		if (sprl_emmc_read(base, b, 1)) {
			continue;
		}
		memcpy(&h, b, sizeof(h));
		if (!sprl_cat_hdr_ok(&h, eng_crc32(b, offsetof(struct sprl_cat_hdr, hdr_crc)), end)) {
			continue;
		}
		/* entries crc, block by block (crc32 chained: ~crc in, ~crc out) */
		uint32_t left = h.count * SPRL_CAT_ENTRY;
		bool ok = true;

		for (uint32_t k = 0; ok && left; k++) {
			uint32_t m = MIN(left, 512u);

			ok = sprl_emmc_read(base + 1 + k, b, 1) == 0;
			for (uint32_t j = 0; ok && j < m; j++) {
				crc ^= b[j];
				for (int x = 0; x < 8; x++) {
					crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
				}
			}
			left -= m;
		}
		if (ok && ~crc == h.entries_crc && (active < 0 || sprl_cat_newer(h.seq, seq))) {
			active = c;
			seq = h.seq;
			count = h.count;
		}
	}
	for (int i = 0; active >= 0 && i < count; i++) {
		struct sprl_cat_entry e;
		uint32_t base = SPRL_SONG_CAT + active * SPRL_SONG_CAT_COPY;

		if (i % (512 / SPRL_CAT_ENTRY) == 0 &&
		    sprl_emmc_read(base + 1 + i * SPRL_CAT_ENTRY / 512, b, 1)) {
			break;
		}
		memcpy(&e, b + i * SPRL_CAT_ENTRY % 512, sizeof(e));
		if (!sprl_cat_entry_ok(&e, end) ||
		    (e.flags & (SPRL_CAT_F_JAM | SPRL_CAT_F_SET | SPRL_CAT_F_HIDDEN))) {
			continue;
		}
		items[nitems++] = (struct eng_item){.lba = e.start, .blocks = e.len};
	}
	/* the engine reads the other headers itself when they are cued */
	for (int i = 0; first < 0 && i < nitems; i++) {
		if (sprl_emmc_read(items[i].lba, b, 1) == 0 &&
		    sprl_song_hdr_ok((const void *)b, eng_crc32(b, 508), items[i].blocks) &&
		    eng_song_parse(b, items[i].lba, items[i].blocks, s) == 0) {
			first = i;
		}
	}
	return first;
}

/* ---- audio ---- */

void sprl_on_exit(void)
{
	atomic_set(&stopping, 1);
	(void)k_sem_take(&audio_down, K_MSEC(800));
	(void)k_sem_take(&emmc_down, K_MSEC(800));
}

void sprl_on_poweroff(void)
{
	sprl_on_exit();
}

static void render(int16_t *out)
{
#ifndef CONFIG_ARCH_POSIX
	uint32_t t0 = DWT->CYCCNT;
#endif
	eng_render(&eng, out);
#ifndef CONFIG_ARCH_POSIX
	uint32_t cyc = DWT->CYCCNT - t0;

	sp1ll_diag.peak_cycles = MAX(sp1ll_diag.peak_cycles, cyc);
	sp1ll_diag.over_budget += cyc > 64000000u / ENG_RATE * ENG_BLOCK;
	/* the CPU guard: a block over 90 % fades the newest effect (one per 20 ms fade) */
	static uint32_t guard_at;

	if (cyc > 64000000u / ENG_RATE * ENG_BLOCK / 10 * 9 && sp1ll_diag.blocks - guard_at > 10) {
		guard_at = sp1ll_diag.blocks;
		post_in((struct eng_ev){.type = ENG_EV_CPU});
	}
#endif
	sp1ll_diag.blocks++;
	sprl_wdt_channel_feed(ch_audio);
}

#ifdef CONFIG_ARCH_POSIX

/* native_sim: one block per 2 ms of simulated time, into --sprl-audio=wav. The sim's
 * kernel tick is coarser (10 ms), so each wake renders the blocks that are due.
 */
static int run_audio(void)
{
	static int16_t out[ENG_BLOCK * 2];
	int64_t next = k_uptime_get();

	while (!atomic_get(&stopping)) {
		while (next <= k_uptime_get()) {
			render(out);
			sprl_sim_audio(out, ENG_BLOCK);
			next += 2;
		}
		k_sleep(K_TIMEOUT_ABS_MS(next));
	}
	return 0;
}

#else

K_MEM_SLAB_DEFINE_STATIC(tx_slab, BLOCK_BYTES, CONFIG_I2S_NRFX_TX_BLOCK_COUNT + 2, 4);
static const struct device *const i2s = DEVICE_DT_GET(DT_NODELABEL(i2s0));
static atomic_t codec_rc = ATOMIC_INIT(-EINPROGRESS);

static void codec_start(struct k_work *w)
{
	ARG_UNUSED(w);
	atomic_set(&codec_rc, sp1_codecs_start());
}
static K_WORK_DEFINE(codec_work, codec_start);

static int begin_stream(void)
{
	const struct i2s_config cfg = {
		.word_size = 16, .channels = 2, .format = I2S_FMT_DATA_FORMAT_I2S,
		.options = I2S_OPT_FRAME_CLK_TARGET | I2S_OPT_BIT_CLK_TARGET,
		.frame_clk_freq = ENG_RATE, .block_size = BLOCK_BYTES, .mem_slab = &tx_slab,
		.timeout = 100,
	};
	int rc = i2s_configure(i2s, I2S_DIR_TX, &cfg);

	for (int i = 0; rc == 0 && i < CONFIG_I2S_NRFX_TX_BLOCK_COUNT; i++) {
		void *blk;

		rc = k_mem_slab_alloc(&tx_slab, &blk, K_NO_WAIT);
		if (rc == 0) {
			memset(blk, 0, BLOCK_BYTES);
			rc = i2s_write(i2s, blk, BLOCK_BYTES);
			if (rc) {
				k_mem_slab_free(&tx_slab, blk);
			}
		}
	}
	return rc ? rc : i2s_trigger(i2s, I2S_DIR_TX, I2S_TRIGGER_START);
}

/* The codecs clock the I2S (target mode). Their setup runs on the workqueue while silence
 * streams; a codec that fails leaves the stream running (no sound, the controls still work).
 */
static int run_audio(void)
{
	int rc = sp1_codecs_power_on();
	int64_t last = k_uptime_get();

	if (rc == 0) {
		rc = begin_stream();
	}
	if (rc) {
		return rc;
	}
	k_work_submit(&codec_work);
	while (!atomic_get(&stopping)) {
		void *blk;

		sprl_wdt_channel_feed(ch_audio);
		if (k_uptime_get() - last > STALL_MS) {
			return -ETIMEDOUT; /* no frame clock */
		}
		if (k_mem_slab_alloc(&tx_slab, &blk, K_MSEC(100))) {
			continue;
		}
		render(blk);
		rc = i2s_write(i2s, blk, BLOCK_BYTES);
		if (rc == 0) {
			last = k_uptime_get();
			continue;
		}
		k_mem_slab_free(&tx_slab, blk);
		sp1ll_diag.write_errors++;
		if (rc != -EAGAIN) {
			(void)i2s_trigger(i2s, I2S_DIR_TX, I2S_TRIGGER_DROP);
			k_msleep(5);
			if (begin_stream()) {
				return -EIO;
			}
		}
	}
	return 0;
}

static void audio_off(void)
{
	struct k_work_sync sync;

	k_work_cancel_sync(&codec_work, &sync);
	(void)i2s_trigger(i2s, I2S_DIR_TX, I2S_TRIGGER_DROP);
	k_msleep(5);
	NRF_I2S->ENABLE = I2S_ENABLE_ENABLE_Disabled; /* a target may never see STOPPED */
	sp1_codecs_power_off();
}

#endif

int main(void)
{
	struct eng_cfg cfg;
	struct eng_song song;

	ch_ctrl = sprl_wdt_channel_add("control", 1000);
#ifndef CONFIG_ARCH_POSIX
	DCB->DEMCR |= DCB_DEMCR_TRCENA_Msk;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
#endif
	eng_cfg_default(&cfg);
	cfg.pair_blocks = CONFIG_SPRL_RESTART_PAIR_MS / 2;
	cfg.speed_q16 = CONFIG_SP1LL_SPEED_PCT * 65536u / 100u;
	eng_init(&eng, &cfg,
		 &(struct eng_port){.read = port_read, .playing = port_playing,
				    .poweroff = port_poweroff});
	sprl_exit_enable(true);
	k_work_schedule(&scan_work, K_NO_WAIT);
	sp1ll_diag.song = find_songs(&song); /* bounded, feeds the WDT */
	if (sp1ll_diag.song >= 0) {
		eng_load(&eng, &song);
		eng_set_list(&eng, items, nitems, (uint16_t)sp1ll_diag.song);
	} else {
		sprl_emmc_off(); /* no song: the clock and controls still run, silent */
	}
	ch_audio = sprl_wdt_channel_add("audio", 500);
	ch_emmc = sprl_wdt_channel_add("emmc", 2000);
	k_thread_start(emmc_tid);

	int rc = run_audio();

	sp1ll_diag.status = rc;
#ifndef CONFIG_ARCH_POSIX
	audio_off();
#endif
	k_sem_give(&audio_down);
	/* An audio error: blink Play, wait for the way out (exit, power-off, restart). */
	while (!atomic_get(&stopping)) {
		for (int i = 4; i < 8; i++) {
			eng.led[i] = k_uptime_get_32() % 500 < 250 ? 1023 : 0;
		}
		sprl_wdt_channel_feed(ch_audio);
		k_msleep(50);
	}
	k_sleep(K_FOREVER);
	return 0;
}
