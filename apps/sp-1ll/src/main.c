/*
 * sp-1ll: a 4-stem song player. This file is the SP-1 / native_sim side of the portable
 * engine (engine/engine.h): the audio thread (I2S to the codecs, or the sim's audio sink),
 * the eMMC owner thread (answers the engine's block reads, read only), the control scan
 * (the two key ladders, faders with the rail freeze and the rocker's sag correction, LEDs) and
 * the Function key. The set record's list (its songs checked against their uids) is the set
 * list, else the catalog's songs; the first song is loaded. Every value
 * that depends on the hardware comes from the tuning record (engine/tune.h) in the app store,
 * read once at boot: a bad record runs the compiled defaults and nacks.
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
#include <sprl/handoff.h>
#include <sprl/emmc.h>
#include <sprl/song.h>
#include <sprl/sprl.h>
#include <sprl/store.h>
#include "engine.h"
#include "tune.h"

#ifdef CONFIG_ARCH_POSIX
#include <math.h>
#include <stdlib.h>
#include <cmdline.h>
#include <posix_native_task.h>
#include <sprl/sim.h>
#else
#include <stdarg.h>
#include <soc.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/drivers/uart.h>
#include "codecs.h"
#endif
#ifdef CONFIG_SP1LL_USB_AUDIO
#include "usb.h"
#endif

#define BLOCK_BYTES   (ENG_BLOCK * 4)
#define STALL_MS      500  /* no frame clock that long: the stream is down */
#define RETRY_MS      1000 /* a down stream restarts after 5 ms, doubling up to this */
#define RATE_EVERY_MS 1000

static struct eng eng;
static struct sp1ll_tune tune; /* read at boot, then constant */
static struct k_spinlock in_lock; /* eng_post_input has two producers: keys, control */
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
/* The app store record: the tuning record (kept byte for byte), then the device draws. */
static uint8_t store_rec[512];
static size_t store_len, tune_len;
static bool store_ok;
static uint32_t set_lba, set_len; /* the set record (catalog flag), 0 = none */
static bool draws_stale; /* the store holds draws of another set: cleared by the first save */

/* Read over SWD or from the emulator; not an interface. */
volatile struct {
	uint32_t blocks, peak_cycles, over_budget, write_errors, reads, read_errors, rate;
	int status, song;
	int tune;          /* SP1LL_TUNE_OK / _CLAMPED / _BAD / _NONE */
	uint32_t restarts; /* the stream came back after being down */
} sp1ll_diag = {.song = -1, .tune = SP1LL_TUNE_NONE};

#define LED(node) PWM_DT_SPEC_GET(DT_NODELABEL(node))
static const struct pwm_dt_spec leds[8] = {
	LED(led_track_1), LED(led_track_2), LED(led_track_3), LED(led_track_4),
	LED(led_play_1),  LED(led_play_2),  LED(led_play_3),  LED(led_play_4),
};

#define FADER(name) ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), name)
static const struct adc_dt_spec faders[4] = {
	FADER(fader1), FADER(fader2), FADER(fader3), FADER(fader4),
};

static atomic_t eng_up; /* the engine is initialized: the scan may post to it */

static void post_in(struct eng_ev ev)
{
	if (!atomic_get(&eng_up)) {
		return; /* the scan runs from boot; the engine starts after the record is read */
	}
	k_spinlock_key_t k = k_spin_lock(&in_lock);

	(void)eng_post_input(&eng, ev);
	k_spin_unlock(&in_lock, k);
}

/* ---- port ---- */

static atomic_t rd_pend; /* a read waits in rq */

static void port_read(void *ctx, uint32_t lba, uint32_t n, uint8_t *dst)
{
	ARG_UNUSED(ctx);
	rq.lba = lba;
	rq.n = n;
	rq.dst = dst;
	atomic_set(&rd_pend, 1);
	k_sem_give(&rd_go);
}

/* The jam's mode changed or its ring wants work: wake the eMMC thread. */
static void port_jam(void *ctx)
{
	ARG_UNUSED(ctx);
	k_sem_give(&rd_go);
}

/* The stream is down: the engine runs on (keys, stop, power-off), nothing is heard. Set and
 * read on the audio thread only, like port_playing.
 */
static bool stream_down;

static void port_playing(void *ctx, bool on)
{
	ARG_UNUSED(ctx);
	sprl_exit_enable(!on || stream_down); /* Track1+4 never exits while playing (heard) */
}

static void set_down(bool down)
{
	stream_down = down;
	sprl_exit_enable(down || !eng.playing);
}

static void port_poweroff(void *ctx)
{
	ARG_UNUSED(ctx);
	atomic_set(&want_off, 1); /* the control scan calls sprl_poweroff() */
}

/* ---- keys ---- */

static atomic_t fn_down; /* Function is held (the key routing's restart is without it) */
static atomic_t vroute;  /* the set's key routing (ENG_VR_*), for the kit's restart */

/* Function (gpio-keys). The ladder keys are decoded in the control scan. */
static void on_key(struct input_event *evt, void *user)
{
	ARG_UNUSED(user);
	if (evt->type == INPUT_EV_KEY && evt->code == INPUT_KEY_MENU) {
		atomic_set(&fn_down, evt->value != 0);
		post_in((struct eng_ev){.type = ENG_EV_KEY, .a = ENG_FN, .v = evt->value != 0});
	}
}
INPUT_CALLBACK_DEFINE(NULL, on_key, NULL);

/* ---- control scan: ladders, faders, LEDs (system workqueue, with adc-keys: one SAADC user) */

/* The ladders are decoded here from the tuning record's levels, like adc-keys does (the
 * nearest level, two samples in a row). The board's adc_keys_track still runs for the kit:
 * the Track1+4 exit keeps its compiled levels whatever the record says. The vol ladder's keys
 * are also reported as input events, so the kit's restart sees the vol+ & vol- pair (its
 * level is the record's pair_mv: 0, the default until it is measured, never decodes it).
 */
#define KEYS_T DT_NODELABEL(adc_keys_track)
#define KEYS_V DT_NODELABEL(adc_keys_transport)
#define LEVELS(node, key) DT_PROP(DT_CHILD(node, key), press_thresholds_mv)
static const struct adc_dt_spec ladders[2] = {ADC_DT_SPEC_GET(KEYS_T), ADC_DT_SPEC_GET(KEYS_V)};
static const uint16_t lv_t[4][8] = {LEVELS(KEYS_T, track_1), LEVELS(KEYS_T, track_2),
				    LEVELS(KEYS_T, track_3), LEVELS(KEYS_T, track_4)};
static const uint16_t lv_play[] = LEVELS(KEYS_T, play_key);
static const uint16_t lv_rwd[] = LEVELS(KEYS_V, rocker_rwd);
static const uint16_t lv_vdn[] = LEVELS(KEYS_V, volume_down);
static const uint16_t lv_fwd[] = LEVELS(KEYS_V, rocker_fwd);
static const uint16_t lv_vup[] = LEVELS(KEYS_V, volume_up);
BUILD_ASSERT(ARRAY_SIZE(lv_play) == 4 && ARRAY_SIZE(lv_rwd) == 2 && ARRAY_SIZE(lv_fwd) == 2,
	     "the tuning record's ladder layout");
BUILD_ASSERT(ARRAY_SIZE(lv_vdn) >= 2 && ARRAY_SIZE(lv_vup) >= 2, "the tuning record's ladder");

/* The compiled ladder defaults: the board's devicetree levels (the kit decodes the same). A
 * level listed under several Track keys is their combination; one listed under both vol keys
 * is the pair (only a test snippet has one).
 */
static void ladder_defaults(struct sp1ll_tune *t)
{
	for (int k = 0; k < 4; k++) {
		for (int i = 0; i < 8; i++) {
			unsigned m = 0;

			for (int j = 0; j < 4; j++) {
				for (int x = 0; x < 8; x++) {
					m |= lv_t[j][x] == lv_t[k][i] ? 1u << j : 0;
				}
			}
			t->v[SP1LL_T_TRACK_1 + m - 1] = lv_t[k][i];
		}
	}
	for (int i = 0; i < 4; i++) {
		t->v[SP1LL_T_PLAY_1 + i] = lv_play[i];
	}
	t->v[SP1LL_T_RWD_LO] = lv_rwd[0];
	t->v[SP1LL_T_RWD_HI] = lv_rwd[1];
	t->v[SP1LL_T_VDN_LO] = lv_vdn[0];
	t->v[SP1LL_T_VDN_HI] = lv_vdn[1];
	t->v[SP1LL_T_FWD_LO] = lv_fwd[0];
	t->v[SP1LL_T_FWD_HI] = lv_fwd[1];
	t->v[SP1LL_T_VUP_LO] = lv_vup[0];
	t->v[SP1LL_T_VUP_HI] = lv_vup[1];
	for (size_t i = 2; i < ARRAY_SIZE(lv_vdn); i++) {
		for (size_t j = 2; j < ARRAY_SIZE(lv_vup); j++) {
			t->v[SP1LL_T_PAIR] = lv_vdn[i] == lv_vup[j] ? lv_vdn[i] : t->v[SP1LL_T_PAIR];
		}
	}
}

static int route_dead(void)
{
	return atomic_get(&vroute) == ENG_VR_NO_DN ? ENG_VDN : ENG_VUP;
}

static const uint16_t vol_code[ENG_KEYS] = {
	[ENG_RWD] = INPUT_KEY_BACK, [ENG_FWD] = INPUT_KEY_FASTFORWARD,
	[ENG_VDN] = INPUT_KEY_VOLUMEDOWN, [ENG_VUP] = INPUT_KEY_VOLUMEUP,
};

/* One ladder sample: keys that changed go to the engine (and the vol ones to the kit). */
static void ladder_scan(int c, struct sp1ll_ladder *l)
{
	int16_t raw = 0;
	struct adc_sequence seq = {.buffer = &raw, .buffer_size = sizeof(raw)};
	int32_t mv;

	if (adc_sequence_init_dt(&ladders[c], &seq) || adc_read_dt(&ladders[c], &seq)) {
		return;
	}
	mv = raw;
	if (adc_raw_to_millivolts_dt(&ladders[c], &mv)) {
		return;
	}
	uint16_t chg = sp1ll_ladder_step(l, (int)mv);

	for (int k = 0; chg && k < ENG_KEYS; k++) {
		bool dn = l->state >> k & 1u;

		if (!(chg >> k & 1u)) {
			continue;
		}
		post_in((struct eng_ev){.type = ENG_EV_KEY, .a = (uint8_t)k, .v = dn});
		if (dn && atomic_get(&fn_down)) {
			sprl_deadman_defer(); /* a press under Function: the layer is in use */
		}
		if (vol_code[k] && !(atomic_get(&vroute) && k == route_dead())) {
			(void)input_report_key(NULL, vol_code[k], dn, true, K_FOREVER);
		}
	}
}

/* The restart with a dead vol key (the set's key routing): Track 2 + Track 3 (exactly) + the
 * live vol key, Function up, stand in for the pair: while they are held the kit sees the dead
 * key down too, so its own gesture (countdown, 2 s, release, sprl_restart()) runs unchanged.
 * Here on the workqueue with the ladders, like the stock pair: the engine thread may hang. No
 * row of the map uses it: with 2+ Track keys held the vol keys do nothing (setup is one Track),
 * and under Function the Track keys are chords. With Function held it never arms.
 */
static void route_restart(const struct sp1ll_ladder *lad)
{
	static bool sent;
	int dead = route_dead();
	unsigned tracks = lad[0].state & (BIT(ENG_T1) | BIT(ENG_T2) | BIT(ENG_T3) | BIT(ENG_T4));
	bool want = atomic_get(&vroute) && tracks == (BIT(ENG_T2) | BIT(ENG_T3)) &&
		    (lad[1].state & BIT(ENG_VUP + ENG_VDN - dead)) && !atomic_get(&fn_down);

	if (want != sent) {
		sent = want;
		(void)input_report_key(NULL, vol_code[dead], want, true, K_FOREVER);
	}
}

/* Ladder keys load the fader rail: no fader reads while one is down, and a short settle
 * after. The rocker alone is the exception (mix-in faders): its sag is a gain, undone with
 * Wakes' model true = loaded x (1 + K x X), X = r / (A - r) the ladder load of rwd / fwd
 * (apps/wakes/src/sp1_controls.c: K 0.0178 from the measured Play load, A 3604, fwd 1216,
 * rwd 403; all in the tuning record). A key counts from its first sample, before the two
 * samples that report it.
 */
#define LADDER_KEYS (BIT(ENG_T1) | BIT(ENG_T2) | BIT(ENG_T3) | BIT(ENG_T4) | BIT(ENG_PLAY) | \
		     BIT(ENG_RWD) | BIT(ENG_FWD) | BIT(ENG_VDN) | BIT(ENG_VUP))

static float rail_gain(atomic_val_t keys)
{
	float r = keys == BIT(ENG_FWD) ? tune.v[SP1LL_T_SAG_FWD]
		  : keys == BIT(ENG_RWD) ? tune.v[SP1LL_T_SAG_RWD]
					 : -1.0f;

	if (!keys) {
		return 1.0f;
	}
	if (!tune.v[SP1LL_T_ROCKER_FADERS] || r < 0.0f) {
		return 0.0f; /* 0: not readable */
	}
	return 1.0f + (float)tune.v[SP1LL_T_SAG_K] * 1e-5f * r / ((float)tune.v[SP1LL_T_SAG_A] - r);
}

static bool relad; /* the record changed the ladders: rebuild them (the scan is stopped) */

/* ---- the sag log: numbers for a rail correction of the other ladder keys ----
 * One ladder key down alone for SAG_HOLD_MS: the four raw fader readings from the last scan
 * before it and four taken now, under it, as a console line (README "CPU report": `sag`). At
 * most one a second; nothing here reaches the engine. sag_say() prints (the report's thread on
 * the device) and clears sag.busy; until then the scan leaves sag.v alone.
 */
#define SAG_HOLD_MS 300
static struct {
	int16_t v[8]; /* before x 4, during x 4 */
	uint8_t key;
	atomic_t busy;
} sag;
static void sag_say(void);

/* ---- USB audio in: the host's stream into the engine's live input (engine/live.h) ---- */

#if defined(CONFIG_SP1LL_USB_AUDIO)
void sp1ll_usb_audio(const int16_t *pcm, unsigned frames)
{
	live_put(&eng.lv.l.in, pcm, frames, DWT->CYCCNT);
}

void sp1ll_usb_gain(uint32_t q16)
{
	atomic_store(&eng.lv.l.in.gain, q16);
}

void sp1ll_usb_midi(uint8_t st, uint16_t pos)
{
	(void)eng_midi_put(&eng, st, pos, DWT->CYCCNT);
}

/* Packets are received (ISO OUT queued, SOF on) only once the live entry is cued or taken:
 * an open stream that is not cued costs nothing (the host's packets go unanswered).
 */
static bool usb_poll(void)
{
	return sp1ll_usb_poll(eng.lv.armed && (eng.lv.cued || eng.lv.vn >= 0));
}

static uint32_t live_now(void)
{
	return DWT->CYCCNT;
}
#elif defined(CONFIG_ARCH_POSIX)
/* Test hook --sp1ll-live=from:to:ppm (ms of sim time; to 0 = for good): a USB host opens the
 * stream at `from` and closes it at `to`, its clock ppm off the device's; while the engine
 * admits the stream it sends a 1 kHz sine (left; right = -left / 2) at -6 dBFS, a 48-frame
 * packet per ms of its clock, stamped in us of sim time (as the device stamps with its
 * counter). Packets are made at each block's claim: deterministic.
 */
static char *live_opt;
static int64_t live_from = -1, live_to;
static double live_ppm;
static uint32_t live_us; /* this block's claim */

static void live_args(void)
{
	static struct args_struct_t opts[] = {
		{.option = "sp1ll-live", .name = "from:to:ppm", .type = 's', .dest = &live_opt,
		 .descript = "test hook: a USB audio host streams from..to ms (to 0 = for good)"},
		ARG_TABLE_ENDMARKER};

	native_add_command_line_opts(opts);
}
NATIVE_TASK(live_args, PRE_BOOT_1, 31);

static bool usb_poll(void)
{
	int64_t t = k_uptime_get();

	return live_from >= 0 && t >= live_from && (!live_to || t < live_to);
}

static void live_host(int64_t ms)
{
	static int64_t pkt;
	static uint32_t ph;
	int16_t pcm[2 * 48];

	if (!live_opt) {
		return;
	}
	if (live_from < 0) {
		char *end;

		live_from = strtoll(live_opt, &end, 10);
		live_to = *end == ':' ? strtoll(end + 1, &end, 10) : 0;
		live_ppm = *end == ':' ? strtod(end + 1, NULL) : 0.0;
	}
	for (;;) { /* packet k at k ms of the host's clock */
		int64_t at = (int64_t)((double)pkt * 1000.0 / (1.0 + live_ppm * 1e-6));

		if (at > ms * 1000) {
			break;
		}
		pkt++;
		if (!eng.lv.armed || at < live_from * 1000 || (live_to && at >= live_to * 1000)) {
			continue;
		}
		for (int i = 0; i < 48; i++, ph = (ph + 1) % 48) { /* 1 kHz: 48 frames a cycle */
			pcm[2 * i] = (int16_t)lrint(16384.0 * sin(ph * (2.0 * 3.14159265358979 / 48.0)));
			pcm[2 * i + 1] = (int16_t)(-pcm[2 * i] / 2);
		}
		live_put(&eng.lv.l.in, pcm, 48, (uint32_t)at);
	}
}

static uint32_t live_now(void)
{
	return live_us;
}

/* Test hook --sp1ll-midi=from:to:bpm[:start] (ms of sim time; to 0 = for good): a USB-MIDI host
 * sends its clock (24 a beat) from `from` until `to`, and a Start just before its first clock at
 * or after `start` (0: none). Each message is stamped at its arrival, the next 1 ms USB frame +
 * 0-150 us (a fixed xorshift), as the device stamps with its counter; made at each block's
 * claim: deterministic.
 */
static char *midi_opt;
static double midi_from = -1.0, midi_to, midi_per, midi_start;

static void midi_args(void)
{
	static struct args_struct_t opts[] = {
		{.option = "sp1ll-midi", .name = "from:to:bpm[:start]", .type = 's', .dest = &midi_opt,
		 .descript = "test hook: a USB-MIDI host's clock from..to ms (to 0 = for good)"},
		ARG_TABLE_ENDMARKER};

	native_add_command_line_opts(opts);
}
NATIVE_TASK(midi_args, PRE_BOOT_1, 32);

static void midi_host(int64_t ms)
{
	static uint32_t i, x = 0x9E3779B9u;
	static double arr = -1.0;
	static bool started;

	if (!midi_opt) {
		return;
	}
	if (midi_from < 0.0) {
		char *end;

		midi_from = strtod(midi_opt, &end);
		midi_to = *end == ':' ? strtod(end + 1, &end) : 0.0;
		midi_per = 60e6 / (*end == ':' ? strtod(end + 1, &end) : 120.0) / 24.0;
		midi_start = *end == ':' ? strtod(end + 1, NULL) : 0.0;
	}
	for (;;) {
		double t = midi_from * 1000.0 + midi_per * i;

		if (midi_to > 0.0 && t >= midi_to * 1000.0) {
			return;
		}
		if (arr < 0.0) {
			x ^= x << 13;
			x ^= x >> 17;
			x ^= x << 5;
			arr = ceil(t / 1000.0) * 1000.0 + (double)(x % 151u);
		}
		if (arr > (double)ms * 1000.0) {
			return;
		}
		if (midi_start > 0.0 && !started && t >= midi_start * 1000.0) {
			(void)eng_midi_put(&eng, 0xFA, 0, (uint32_t)arr);
			started = true;
		}
		(void)eng_midi_put(&eng, 0xF8, 0, (uint32_t)arr);
		i++;
		arr = -1.0;
	}
}
#else
static bool usb_poll(void)
{
	return false;
}

static uint32_t live_now(void)
{
	return 0;
}
#endif

static void scan(struct k_work *w)
{
	static bool setup;
	static struct sp1ll_ladder lad[2];
	static uint8_t settle;
	static uint16_t sent[4] = {0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF};
	static int64_t sent_at[4];
	static uint16_t shown[8] = {0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF};
	static unsigned n;
	const unsigned tick = tune.v[SP1LL_T_SCAN_MS];
	const uint8_t settled = (uint8_t)((tune.v[SP1LL_T_SETTLE_MS] + tick - 1) / tick);
	const int full = tune.v[SP1LL_T_FADER_FULL], off = tune.v[SP1LL_T_FADER_OFFSET];
	int64_t now = k_uptime_get();

	sprl_wdt_channel_feed(ch_ctrl);
	if (atomic_get(&want_off) && !atomic_get(&stopping)) {
		sprl_poweroff();
	}
	for (int i = 0; !setup && i < 6; i++) { /* retried: adc-keys may be mid-conversion */
		if (adc_channel_setup_dt(i < 4 ? &faders[i] : &ladders[i - 4])) {
			break;
		}
		setup = i == 5;
		if (setup) {
			sp1ll_ladder_track(&lad[0], &tune);
			sp1ll_ladder_vol(&lad[1], &tune);
		}
	}
	if (setup && relad) {
		relad = false;
		sp1ll_ladder_track(&lad[0], &tune);
		sp1ll_ladder_vol(&lad[1], &tune);
	}
	for (int c = 0; setup && c < 2; c++) {
		ladder_scan(c, &lad[c]);
	}
	route_restart(lad);
	static atomic_val_t was;
	atomic_val_t keys = (lad[0].state | lad[0].last | lad[1].state | lad[1].last) & LADDER_KEYS;
	float gain = rail_gain(keys);
	int16_t raws[4];
	bool got[4] = {false};

	static uint32_t sag_t0; /* the uptime one key went down alone, ms | 1 (0: none, or logged) */
	static uint32_t sag_at; /* the last line's uptime, ms */

	if (keys != was) {
		sag_t0 = keys && !(keys & (keys - 1)) ? (uint32_t)now | 1u : 0;
	}
	settle = keys != was || gain == 0.0f ? 0 : MIN(settle + 1, settled);
	was = keys;
	for (int i = 0; setup && settle == settled && i < 4; i++) {
		struct adc_sequence seq = {.buffer = &raws[i], .buffer_size = sizeof(raws[i])};

		raws[i] = 0;
		got[i] = !adc_sequence_init_dt(&faders[i], &seq) && !adc_read_dt(&faders[i], &seq);
	}
	if (sag_t0 && (int32_t)((uint32_t)now - sag_t0) >= SAG_HOLD_MS) { /* (| 1: it may be 1 ahead) */
		bool ok = !atomic_get(&sag.busy) && (uint32_t)now - sag_at >= 1000u;

		sag_t0 = 0; /* once a press */
		for (int i = 0; ok && i < 4; i++) {
			struct adc_sequence seq = {.buffer = &sag.v[4 + i], .buffer_size = sizeof(sag.v[0])};

			ok = !adc_sequence_init_dt(&faders[i], &seq) && !adc_read_dt(&faders[i], &seq);
		}
		if (ok) {
			sag_at = (uint32_t)now;
			sag.key = (uint8_t)__builtin_ctz((unsigned)keys);
			atomic_set(&sag.busy, 1);
			sag_say();
		}
	}
	if (!keys && settle == settled && got[0] && got[1] && got[2] && got[3] &&
	    !atomic_get(&sag.busy)) {
		memcpy(sag.v, raws, sizeof(raws)); /* the last readings with no key down */
	}
	for (int i = 0; settle == settled && atomic_get(&eng_up) && i < 4; i++) {
		if (!got[i]) {
			continue;
		}
		int raw = MIN(MAX((int)((float)raws[i] * gain + 0.5f) - off, 0), full - off);
		uint16_t v = (uint16_t)(raw * 1023 / (full - off));
		int d = (int)v - (int)sent[i], db = tune.v[SP1LL_T_DEADBAND];
		/* a fader ridden under Function: the layer is in use, as a key press under it is.
		 * A move counts from where the fader stood at the Function press (or at its last
		 * counted move) and only past the macros' pickup, so a still fader's noise never
		 * does; the hold's cap (the SDK's, 120 s) is not ours to restart
		 */
		static uint16_t rode[4] = {0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF};
		int pk = MAX(tune.v[SP1LL_T_MAC_PICKUP], db), m = (int)v - (int)rode[i];

		if (!atomic_get(&fn_down)) {
			rode[i] = 0xFFFF;
		} else if (rode[i] == 0xFFFF) {
			rode[i] = v;
		} else if (m >= pk || m <= -pk) {
			rode[i] = v;
			sprl_deadman_defer();
		}

		if (sent[i] == 0xFFFF || d >= db || d <= -db ||
		    (d != 0 && now - sent_at[i] >= tune.v[SP1LL_T_FLUSH_MS])) {
			sent[i] = v;
			sent_at[i] = now;
			post_in((struct eng_ev){.type = ENG_EV_FADER, .a = (uint8_t)i, .v = v});
		}
	}
	static bool usb_open; /* the host's audio stream as the engine knows it */
	bool o = usb_poll();

	if (atomic_get(&eng_up) && o != usb_open) {
		usb_open = o;
		post_in((struct eng_ev){.type = ENG_EV_USB, .v = o});
	}
	static bool ck_was; /* a USB-MIDI clock: a line when it takes or lets go, then every 2 s */
	static unsigned ck_n;
	bool ck = eng.ck.on;

	if (atomic_get(&eng_up) && (ck != ck_was || (ck && ++ck_n % MAX(2000u / tick, 1u) == 0))) {
		uint32_t b = eng.bpm;

		printk("midi clock %s, %u.%03u BPM\n", ck ? "holds" : "let go", b >> 16,
		       (unsigned)(((b & 0xFFFFu) * 1000u) >> 16));
		ck_was = ck;
	}
	for (int i = 0; i < 8; i++) { /* the record's LED map: engine LED i -> output led_<i+1> */
		const struct pwm_dt_spec *led = &leds[tune.v[SP1LL_T_LED_1 + i]];
		uint16_t d = eng.led[i];

		if (d != shown[i] && sprl_led_set(led, led->period / 1023u * d) == 0) {
			shown[i] = d; /* -EBUSY while the kit draws: try again next tick */
		}
	}
#ifndef CONFIG_ARCH_POSIX
	if (++n % MAX(32u / tick, 1u) == 0) {
		sp1_codecs_poll_jack(); /* speaker / headphones, ~every 32 ms */
	}
#else
	ARG_UNUSED(n);
#endif
	if (!atomic_get(&stopping)) {
		k_work_schedule(k_work_delayable_from_work(w), K_MSEC(tick));
	}
}
static K_WORK_DELAYABLE_DEFINE(scan_work, scan);

/* ---- eMMC owner: the engine's reads, one in flight ---- */

/* The device draws into the app store once a draw context ends with changes, only while
 * stopped (one save writes the record whole); the tuning part goes back as it was read. Runs
 * on this thread, the card's only user once the audio runs.
 */
static void draws_save(int ms)
{
	static uint32_t saved;
	uint32_t seq = *(volatile uint32_t *)&eng.draw.seq;

	if (!store_ok || (seq == saved && !draws_stale) || *(volatile bool *)&eng.draw.on ||
	    *(volatile bool *)&eng.playing) {
		return;
	}
	tune_len = tune_len ? tune_len : sp1ll_tune_empty(store_rec);
	eng_draws_pack(&eng, store_rec + tune_len);
	if (*(volatile uint32_t *)&eng.draw.seq != seq || *(volatile bool *)&eng.draw.on) {
		return; /* drawn meanwhile: the next round */
	}
	if (sprl_store_save(store_rec, tune_len + ENG_DRAWS, k_uptime_get() + ms) == 0) {
		saved = seq;
		draws_stale = false;
	}
}

/* The engine's read, if one waits (the jams' writes and reads go between them). */
static void serve_read(void)
{
	static uint32_t blocks, rate;
	static int64_t busy_us, since;

	if (!rate) {
		rate = tune.v[SP1LL_T_READ_SEED]; /* the EWMA's seed */
		since = k_uptime_get();
	}
	if (!atomic_cas(&rd_pend, 1, 0)) {
		return;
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

		rate = (3 * rate + r) / 4;
		sp1ll_diag.rate = rate;
		(void)eng_post_io(&eng, (struct eng_ev){.type = ENG_EV_RATE, .v = (uint16_t)rate});
		blocks = 0;
		busy_us = 0;
		since = k_uptime_get();
	}
}

static bool jam_io(void);
static void jam_finish(void);

static void emmc_main(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	while (!atomic_get(&stopping)) {
		sprl_wdt_channel_feed(ch_emmc);
		draws_save(400);
		/* a jam recording or playing: its I/O between the reads, every 2 ms */
		(void)k_sem_take(&rd_go, K_MSEC(eng.jam.mode >= ENG_JAM_REC ? 2 : 250));
		serve_read();
		for (int i = 0; i < 8 && !atomic_get(&rd_pend) && jam_io(); i++) {
		}
	}
	jam_finish(); /* exit, restart, power-off: a recording is committed */
	draws_save(300); /* exit and power-off come stopped: a draw just made is kept */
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
/* boot reads (the catalog, the first header, the set record); then the jams' block: the start
 * state the engine writes, the event block being filled or read, the index copy
 */
static uint8_t boot_b[512];
static bool no_card, win_ok; /* no card answered (the store need not wait); windows set */

/* The jam pool (CONTRACTS §12.5): the catalog entry with the jam flag, sized by the studio.
 * Blocks 0-1 header copies, 2-33 / 34-65 index copies, data from 66. sp-1ll's only write
 * window in the song data is this extent (the driver's, and pool_wr's own check).
 */
#define POOL_IDX  2u
#define POOL_DATA 66u
#define POOL_JAMS 256u
#define POOL_MAGIC "SP1LJPL1"
#define JAM_MAGIC  "SP1LJAM1"
static struct {
	uint32_t lba, len;   /* the extent, 0 = none */
	uint32_t seq, wp, count, next, icrc;
	uint8_t act;         /* the active index copy */
	bool ok;
} pool;

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* The set record's set list (CONTRACTS §12.4: blocks 1-8, 16 B an item): songs by extent,
 * each header read and its crc32 checked against the item's uid (a song gone or replaced is
 * stepped over), scenes (a block of the record), separators and jams (stepped over). Returns
 * the items, 0 = none or a bad list (the catalog order stays).
 */
static uint16_t set_list(void)
{
	uint8_t *b = boot_b;
	uint32_t crc = 0xFFFFFFFFu, want;
	uint16_t n;
	uint8_t nsc;

	if (sprl_emmc_read(set_lba, b, 1) || memcmp(b, ENG_SET_MAGIC, 8) ||
	    le32(b + 508) != eng_crc32(b, 508)) {
		return 0;
	}
	n = (uint16_t)(b[92] | b[93] << 8);
	nsc = MIN(b[94], ENG_SCENES);
	want = le32(b + 160);
	if (!n || n > SPRL_CAT_MAX || set_len < ENG_SET_ITEMS + (n + 31u) / 32u) {
		return 0;
	}
	for (uint32_t k = 0; k < (n + 31u) / 32u; k++) {
		uint32_t uid[32], m = MIN(32u, n - 32u * k);

		sprl_wdt_channel_feed(ch_ctrl);
		if (sprl_emmc_read(set_lba + ENG_SET_ITEMS + k, b, 1)) {
			return 0;
		}
		for (uint32_t j = 0; j < m * 16u; j++) { /* crc32 chained over the items */
			crc ^= b[j];
			for (int x = 0; x < 8; x++) {
				crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
			}
		}
		for (uint32_t j = 0; j < m; j++) {
			const uint8_t *p = b + 16 * j;
			uint32_t start = le32(p + 8), len = le32(p + 12);
			struct eng_item *it = &items[32 * k + j];

			uid[j] = le32(p + 4);
			*it = (struct eng_item){.kind = ENG_IT_NONE};
			if (p[0] == 1 && sprl_song_inside(song_lo, song_hi, start, len)) {
				*it = (struct eng_item){.lba = start, .blocks = len, .swap = p[1]};
			} else if (p[0] == 3) { /* a jam by its id: found in the pool later (jam_items) */
				*it = (struct eng_item){.lba = uid[j] & 0x0FFFFFFFu, .kind = ENG_IT_JAM};
			} else if (p[0] == 2 && p[1] < nsc && ENG_SET_SCENES + p[1] < set_len) {
				*it = (struct eng_item){.lba = set_lba + ENG_SET_SCENES + p[1], .blocks = 1,
							.kind = ENG_IT_SCENE};
			}
		}
		for (uint32_t j = 0; j < m; j++) {
			struct eng_item *it = &items[32 * k + j];

			if (it->kind == ENG_IT_SONG &&
			    (sprl_emmc_read(it->lba, b, 1) ||
			     !sprl_song_hdr_ok((const void *)b, eng_crc32(b, 508), it->blocks) ||
			     !eng_uid_ok(uid[j], b))) {
				it->kind = ENG_IT_NONE;
			}
		}
	}
	return ~crc == want ? n : 0;
}

static int find_songs(struct eng_song *s)
{
	uint8_t *b = boot_b;
	uint32_t cap = 0, end, seq = 0;
	int active = -1, count = 0, first = -1;

	if (sprl_emmc_init(&cap)) {
		no_card = true; /* the store need not wait for it again */
		return -1;
	}
	if (!(end = sprl_song_data_end(cap))) {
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
	for (int pass = 0; active >= 0 && pass < 2; pass++) {
		nitems = 0;
		for (int i = 0; i < count; i++) {
			struct sprl_cat_entry e;
			uint32_t base = SPRL_SONG_CAT + active * SPRL_SONG_CAT_COPY;

			if (i % (512 / SPRL_CAT_ENTRY) == 0 &&
			    sprl_emmc_read(base + 1 + i * SPRL_CAT_ENTRY / 512, b, 1)) {
				break;
			}
			memcpy(&e, b + i * SPRL_CAT_ENTRY % 512, sizeof(e));
			if (sprl_cat_entry_ok(&e, end) && (e.flags & SPRL_CAT_F_SET) && !set_lba) {
				set_lba = e.start; /* the first set record */
				set_len = e.len;
			}
			if (sprl_cat_entry_ok(&e, end) && (e.flags & SPRL_CAT_F_JAM) && !pool.lba &&
			    e.len > POOL_DATA + 64) {
				pool.lba = e.start; /* the first jam pool */
				pool.len = e.len;
			}
			if (!sprl_cat_entry_ok(&e, end) ||
			    (e.flags & (SPRL_CAT_F_JAM | SPRL_CAT_F_SET | SPRL_CAT_F_HIDDEN))) {
				continue;
			}
			items[nitems++] = (struct eng_item){.lba = e.start, .blocks = e.len};
		}
		if (pass || !set_lba) {
			break;
		}
		uint16_t n = set_list(); /* a set list replaces the catalog order */
		bool song = false;

		for (int i = 0; i < n; i++) {
			song |= items[i].kind == ENG_IT_SONG;
		}
		if (song) {
			nitems = n;
			break;
		} /* else: none usable (items written over): the catalog order again */
	}
	/* the engine reads the other headers itself when they are cued */
	for (int i = 0; first < 0 && i < nitems; i++) {
		if (items[i].kind == ENG_IT_SONG && sprl_emmc_read(items[i].lba, b, 1) == 0 &&
		    sprl_song_hdr_ok((const void *)b, eng_crc32(b, 508), items[i].blocks) &&
		    eng_song_parse(b, items[i].lba, items[i].blocks, s) == 0) {
			first = i;
			/* what the song was found to carry: a header that names baked speeds or a
			 * wash the length does not hold plays without them, the steps resampled
			 */
			printk("song %d: baked speeds %02x of %02x, wash levels %u of %u%s\n", i, s->spd & 0x3Fu,
			       b[199] & 0x3Fu, s->nbake, b[499] & 15u,
			       (b[199] & 0x3Fu && !s->spd) || (b[499] & 15u && !s->nbake)
				       ? ": in the header, not usable (length)" : "");
		}
	}
	return first;
}

/* ---- jams: the pool and the log's I/O (eMMC thread; boot) ---- */

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static void put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

/* Pool blocks by number in the pool: every write checked against the pool's extent (the
 * driver's window is the same extent) and the song data.
 */
static int pool_rd(uint32_t k, uint8_t *b)
{
	return k < pool.len && sprl_song_inside(song_lo, song_hi, pool.lba + k, 1)
		       ? sprl_emmc_read(pool.lba + k, b, 1)
		       : -EINVAL;
}

static int pool_wr(uint32_t k, const uint8_t *b, uint32_t n)
{
	return n && k < pool.len && n <= pool.len - k &&
			       sprl_song_inside(song_lo, song_hi, pool.lba + k, n) &&
			       sprl_song_inside(pool.lba, pool.lba + pool.len, pool.lba + k, n)
		       ? sprl_emmc_write(pool.lba + k, b, n)
		       : -EINVAL;
}

static bool pool_hdr(const uint8_t *b)
{
	return !memcmp(b, POOL_MAGIC, 8) && le32(b + 508) == eng_crc32(b, 508) && le32(b + 12) >= POOL_DATA &&
	       le32(b + 16) <= POOL_JAMS && b[24] < 2;
}

static int pool_hdr_write(void)
{
	uint8_t *b = boot_b;

	memset(b, 0, 512);
	memcpy(b, POOL_MAGIC, 8);
	put32(b + 8, pool.seq);
	put32(b + 12, pool.wp);
	put32(b + 16, pool.count);
	put32(b + 20, pool.next);
	b[24] = pool.act;
	put32(b + 28, pool.icrc);
	put32(b + 508, eng_crc32(b, 508));
	return pool_wr(pool.seq & 1u, b, 1); /* the copies alternate: the older is written */
}

/* The newest valid header copy; a pool never formatted (neither valid) is formatted. */
static void pool_open(void)
{
	uint32_t best = 0;
	bool any = false;

	for (uint32_t c = 0; pool.lba && c < 2; c++) {
		if (pool_rd(c, boot_b) || !pool_hdr(boot_b)) {
			continue;
		}
		uint32_t s = le32(boot_b + 8);

		if (!any || sprl_cat_newer(s, best)) {
			any = true;
			best = s;
			pool.seq = s;
			pool.wp = MIN(le32(boot_b + 12), pool.len);
			pool.count = le32(boot_b + 16);
			pool.next = le32(boot_b + 20);
			pool.act = boot_b[24];
			pool.icrc = le32(boot_b + 28);
		}
	}
	if (pool.lba && !any) {
		pool.seq = 1;
		pool.wp = POOL_DATA;
		pool.count = pool.act = pool.icrc = 0;
		pool.next = 1;
		any = pool_hdr_write() == 0;
	}
	pool.ok = any;
}

/* Commit a jam: its index entry into the inactive index copy (the used blocks copied over,
 * the engine's reads served between them), then the header, seq + 1.
 */
static int pool_commit(const uint8_t *ent, uint32_t end)
{
	uint32_t k = pool.count, nb = k / 8u + 1u, crc = 0xFFFFFFFFu, left = (k + 1u) * 64u;
	int rc = 0;

	for (uint32_t i = 0; rc == 0 && i < nb; i++) {
		uint32_t m = MIN(left, 512u);

		if (i * 8u < k) {
			rc = pool_rd(POOL_IDX + 32u * pool.act + i, boot_b);
		} else {
			memset(boot_b, 0, 512);
		}
		if (i == k / 8u) {
			memset(boot_b + (k % 8u) * 64u, 0, 512u - (k % 8u) * 64u);
			memcpy(boot_b + (k % 8u) * 64u, ent, 64);
		}
		for (uint32_t j = 0; j < m; j++) { /* crc32 chained over the entries */
			crc ^= boot_b[j];
			for (int x = 0; x < 8; x++) {
				crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
			}
		}
		left -= m;
		rc = rc ? rc : pool_wr(POOL_IDX + 32u * (1u - pool.act) + i, boot_b, 1);
		serve_read();
	}
	if (rc) {
		return rc;
	}
	pool.seq++;
	pool.wp = end;
	pool.count++;
	pool.next++;
	pool.act = 1u - pool.act;
	pool.icrc = ~crc;
	return pool_hdr_write();
}

static void jam_entry(uint8_t *ent, uint32_t id, uint32_t start, uint32_t len, uint8_t flags,
		      uint32_t dur, uint32_t seed, uint32_t v, uint32_t uid)
{
	memset(ent, 0, 64);
	put32(ent, id);
	put32(ent + 4, start);
	put32(ent + 8, len);
	ent[13] = flags; /* bit 0: recovered after a power cut */
	put32(ent + 16, dur);
	put32(ent + 20, seed);
	put32(ent + 24, v);
	put32(ent + 28, uid);
	snprintk((char *)ent + 32, 16, "jam %03u", id % 1000u);
}

/* A log block's head: u16 jam id, u16 seq, u16 crc16 of the payload, u16 bytes used (bits 0-8)
 * + the master record's audio blocks that follow it (bits 9-15).
 */
static bool ev_blk_ok(const uint8_t *b, uint32_t id, uint32_t seq)
{
	uint16_t n = (uint16_t)(b[6] | b[7] << 8) & 0x1FFu;

	return (uint16_t)(b[0] | b[1] << 8) == (uint16_t)id && (uint16_t)(b[2] | b[3] << 8) == seq &&
	       n <= 504 && (uint16_t)(b[4] | b[5] << 8) == eng_crc16(b + 8, 504);
}

static uint32_t ev_audio(const uint8_t *b)
{
	return b[7] >> 1;
}

/* Boot: a jam left open at the write pointer (power cut, crash) is committed up to its last
 * valid log block (and the audio that block names: written before it).
 */
static void pool_recover(void)
{
	uint8_t ent[64];
	uint32_t k = 0, p = 2, seed, v, uid, fl;

	if (!pool.ok || pool.count >= POOL_JAMS || pool.wp + 2 > pool.len || pool_rd(pool.wp, boot_b) ||
	    memcmp(boot_b, JAM_MAGIC, 8) || le32(boot_b + 508) != eng_crc32(boot_b, 508) ||
	    le32(boot_b + 12) != pool.next) {
		return;
	}
	seed = le32(boot_b + 20);
	v = le32(boot_b + 16);
	uid = le32(boot_b + 36);
	fl = 1u | (boot_b[9] & 1u) << 1; /* recovered, master audio */
	while (pool.wp + p < pool.len && pool_rd(pool.wp + p, boot_b) == 0 &&
	       ev_blk_ok(boot_b, pool.next, k) && pool.wp + p + 1 + ev_audio(boot_b) <= pool.len) {
		k++;
		p += 1 + ev_audio(boot_b);
		sprl_wdt_channel_feed(ch_ctrl);
	}
	jam_entry(ent, pool.next, pool.wp, p, (uint8_t)fl, 0, seed, v, uid);
	if (pool_commit(ent, pool.wp + p) == 0) {
		printk("jam %u recovered: %u event blocks, %u audio\n", le32(ent), k, p - 2 - k);
	}
}

static void jam_room(void)
{
	eng.jam.room = pool.ok && pool.count < POOL_JAMS && pool.wp + 2u + 64u <= pool.len;
}

/* The jams group after the set list (newest first, every playback version: one of another
 * may sound different, the take says so) and the set list's jam references resolved by id; a
 * jam not found is stepped over.
 */
static void jam_items(void)
{
	uint16_t first = nitems;

	for (uint16_t i = 0; i < nitems; i++) {
		if (items[i].kind == ENG_IT_JAM) {
			items[i].blocks = 0; /* lba = the id until found */
		}
	}
	for (int32_t k = (int32_t)pool.count - 1; pool.ok && k >= 0; k--) {
		if ((k % 8 == 7 || k == (int32_t)pool.count - 1) &&
		    pool_rd(POOL_IDX + 32u * pool.act + (uint32_t)k / 8u, boot_b)) {
			return;
		}
		const uint8_t *p = boot_b + (k % 8) * 64;
		uint32_t start = le32(p + 4), len = le32(p + 8);

		if (len < 2 || start + len > pool.len) {
			continue;
		}
		struct eng_item it = {.lba = pool.lba + start, .blocks = len, .kind = ENG_IT_JAM};

		for (uint16_t i = 0; i < first; i++) {
			if (items[i].kind == ENG_IT_JAM && !items[i].blocks && items[i].lba == (le32(p) & 0x0FFFFFFFu)) {
				items[i] = it;
			}
		}
		if (nitems < SPRL_CAT_MAX) {
			items[nitems++] = it;
		}
	}
	for (uint16_t i = 0; i < first; i++) {
		if (items[i].kind == ENG_IT_JAM && !items[i].blocks) {
			items[i].kind = ENG_IT_NONE;
		}
	}
}

/* The log's writer and reader: one unit of work a call (a block written or read, bytes moved);
 * true = it did something (call again).
 */
static atomic_t jam_new; /* a jam was committed: the audio thread lists it */
static struct eng_item jam_new_it;
static struct {
	uint32_t gen, rgen, done; /* the recording / replay being served, the last committed */
	uint32_t id, start, seq, used, seed, uid, lost;
	uint32_t pos;             /* recording: the jam's next block */
	uint32_t alost;           /* master record blocks not written (pool full, write error) */
	bool audio;               /* recording with the master record */
	uint32_t k, n, off, cnt;  /* replay: the next event block, the jam's length, bytes pushed / held */
	uint32_t p;               /* replay: the next event block's position in the jam */
	uint32_t rid;             /* replay: the jam's id (an overdub's parent) */
} jw;

#define JAM_AGRP    16u /* master record blocks a write, written before the log block naming them */
#define JAM_LOGROOM 64u /* pool blocks the audio leaves for the log */

/* The recording's block buffer: boot_b, an overdub's in voice 8's cache (boot_b reads its
 * source's log meanwhile).
 */
static uint8_t *rec_b(void)
{
	return eng.jam.od ? eng_jam_odblk(&eng) : boot_b;
}

/* A log block (rec_b) and the master record blocks ready before it: the audio first (one
 * multi-block write per contiguous ring run), then the head that names them. Audio that does
 * not fit (or fails) is dropped and counted; the log goes on.
 */
static int ev_flush(void)
{
	uint8_t *b = rec_b();
	uint32_t a = jw.audio ? MIN(eng_mrec_avail(&eng), 127u) : 0, at = jw.start + jw.pos + 1;
	int rc = 0;

	if (a && at + a + JAM_LOGROOM > pool.len) {
		rc = -ENOSPC;
	}
	for (uint32_t i = 0, n; rc == 0 && i < a; i += n) {
		n = MIN(eng_mrec_run(&eng, i), a - i);
		rc = pool_wr(at + i, eng_mrec_blk(&eng, i), n);
		serve_read();
	}
	eng_mrec_done(&eng, a);
	if (rc) {
		jw.alost += a;
		a = 0;
	}
	put16(b, (uint16_t)jw.id);
	put16(b + 2, (uint16_t)jw.seq);
	put16(b + 6, (uint16_t)((jw.used - 8) | a << 9));
	put16(b + 4, eng_crc16(b + 8, 504));
	rc = jw.start + jw.pos < pool.len ? pool_wr(jw.start + jw.pos, b, 1) : -ENOSPC;
	jw.lost += rc != 0; /* the pool is full (or the write failed): the jam ends there */
	jw.alost += rc ? a : 0;
	jw.seq += rc == 0;
	jw.pos += rc == 0 ? 1 + a : 0;
	memset(b, 0, 512);
	jw.used = 8;
	return rc;
}

static bool jam_rec_io(uint8_t mode, uint32_t gen)
{
	uint8_t *b = rec_b();
	uint8_t od = eng.jam.od;

	if (jw.gen != gen) { /* a new recording: its start state is in rec_b */
		jw.gen = gen;
		jw.id = pool.next;
		jw.start = pool.wp;
		jw.seq = 0;
		jw.lost = jw.alost = 0;
		jw.pos = 2;
		/* the master record: the start state's flags (an overdub's: whether it was armed) */
		jw.audio = od ? od == 2 : b[336 + 47] & 4u;
		jw.seed = le32(b + 336 + 32);
		jw.uid = le32(b + 8);
		for (int n = 1; !jw.uid && n < 4; n++) {
			jw.uid = le32(b + 8 + 16 * n);
		}
		uint32_t uids[4], blk0 = le32(b + 336 + 24);

		for (int n = 0; n < 4; n++) {
			uids[n] = le32(b + 8 + 16 * n);
		}
		jw.lost += pool_wr(jw.start + 1, b, 1) != 0;
		memset(b, 0, 512);
		memcpy(b, JAM_MAGIC, 8);
		b[8] = 1; /* version */
		b[9] = (uint8_t)(jw.audio | (od ? 2u : 0u)); /* flags: bit 0 master audio, 1 overdub */
		put32(b + 12, jw.id);
		put32(b + 16, ENG_PLAY_VER);
		put32(b + 20, jw.seed);
		put32(b + 24, blk0);
		put32(b + 28, od && jw.rgen == gen ? jw.rid : 0); /* the parent: an overdub's source */
		b[32] = 4;
		for (int n = 0; n < 4; n++) {
			put32(b + 36 + 4 * n, uids[n]);
		}
		put32(b + 508, eng_crc32(b, 508));
		jw.lost += pool_wr(jw.start, b, 1) != 0;
		memset(b, 0, 512);
		jw.used = 8;
		return true;
	}
	uint32_t n = eng_jam_get(&eng, b + jw.used, 512 - jw.used);

	jw.used += n;
	if (jw.used == 512 || (jw.audio && eng_mrec_avail(&eng) >= JAM_AGRP)) {
		(void)ev_flush();
		return true;
	}
	if (n || mode != ENG_JAM_RECEND || jw.done == gen || eng.jam.ar == 2) {
		return n != 0;
	}
	/* stopped, drained (the audio's last block padded): the last block, then the commit */
	uint8_t ent[64];
	uint32_t dur = eng.jam.at;

	if (jw.used > 8 || (jw.audio && eng_mrec_avail(&eng))) {
		(void)ev_flush();
	}
	jam_entry(ent, jw.id, jw.start, jw.pos, (uint8_t)(jw.audio << 1 | (od ? 8u : 0u)), dur,
		  jw.seed, ENG_PLAY_VER, jw.uid);
	int rc = pool_commit(ent, jw.start + jw.pos);

	jw.done = gen;
	if (rc == 0) {
		jam_new_it = (struct eng_item){.lba = pool.lba + jw.start, .blocks = jw.pos,
					       .kind = ENG_IT_JAM};
		atomic_set(&jam_new, 1);
	}
	printk("jam %u saved: %u blocks, %u ms, lost %u (ring %u), underruns %u, rc=%d\n", jw.id,
	       jw.pos, dur * 2, jw.lost, eng.jam.lost, eng.underruns, rc);
	if (jw.audio) {
		printk("jam %u audio: %u blocks, gaps %u (ring %u, card %u)\n", jw.id,
		       jw.pos - 2 - jw.seq, eng.jam.adrop + jw.alost, eng.jam.adrop, jw.alost);
	}
	jam_room();
	eng.jam.done = true;
	return false;
}

static bool jam_play_io(uint32_t gen)
{
	uint8_t *b = boot_b;

	if (jw.rgen != gen) { /* a new take: its header (the id), then its event blocks */
		jw.rgen = gen;
		jw.k = jw.off = jw.cnt = 0;
		jw.p = 2;
		jw.n = eng.jam.blocks;
		jw.rid = 0;
		if (sprl_song_inside(song_lo, song_hi, eng.jam.lba, 1) &&
		    sprl_emmc_read(eng.jam.lba, b, 1) == 0 && !memcmp(b, JAM_MAGIC, 8)) {
			jw.rid = le32(b + 12);
			if (le32(b + 16) != ENG_PLAY_VER) {
				printk("jam %u: playback version %u, this sp-1ll plays %u: it may sound "
				       "different\n", jw.rid, le32(b + 16), ENG_PLAY_VER);
			}
		} else {
			jw.n = 0;
		}
		return true;
	}
	if (eng.jam.again) { /* the replay loops: the log once more, from its first event block */
		jw.k = jw.off = jw.cnt = 0;
		jw.p = 2;
		eng.jam.eof = false;
		atomic_thread_fence(memory_order_release);
		eng.jam.again = false;
		return true;
	}
	if (eng.jam.eof) {
		return false;
	}
	if (jw.off < jw.cnt) {
		uint32_t n = eng_jam_put(&eng, b + 8 + jw.off, jw.cnt - jw.off);

		jw.off += n;
		return n != 0;
	}
	if (jw.p >= jw.n) {
		eng.jam.eof = true;
		return false;
	}
	uint32_t lba = eng.jam.lba + jw.p;

	if (!sprl_song_inside(song_lo, song_hi, lba, 1) || sprl_emmc_read(lba, b, 1) ||
	    !ev_blk_ok(b, jw.rid, jw.k)) {
		jw.n = jw.p; /* a bad block: the log ends there */
		return true;
	}
	jw.cnt = (uint32_t)(b[6] | b[7] << 8) & 0x1FFu;
	jw.off = 0;
	jw.k++;
	jw.p += 1 + ev_audio(b); /* the master record's blocks after it: not the replay's */
	return true;
}

static bool jam_io(void)
{
	static uint8_t was;
	uint8_t mode = eng.jam.mode;
	uint32_t gen = eng.jam.gen;

	atomic_thread_fence(memory_order_acquire);
	if (was == ENG_JAM_PLAY && mode != ENG_JAM_PLAY) {
		printk("jam replay: %u checkpoints, %u bad (first at block %u), snaps %u, late %u, "
		       "underruns %u\n", eng.jam.ck, eng.jam.ck_bad, eng.jam.first_bad,
		       eng.jam.snap_bad, eng.jam.late, eng.underruns);
	}
	was = mode;
	if (!pool.ok) {
		return false;
	}
	if (mode == ENG_JAM_REC || mode == ENG_JAM_RECEND) {
		return jam_rec_io(mode, gen);
	}
	if (mode == ENG_JAM_FILL || mode == ENG_JAM_PLAY) {
		bool did = jam_play_io(gen); /* the replay first (its header: an overdub's parent) */

		return eng.jam.od ? jam_rec_io(mode, gen) || did : did;
	}
	return false;
}

/* The way out while recording: the audio thread has stopped (or is stopping); the end event,
 * the rest of the log and the commit, bounded.
 */
static atomic_t audio_gone;

static void jam_finish(void)
{
	if (!pool.ok || ((eng.jam.mode < ENG_JAM_REC || eng.jam.mode > ENG_JAM_RECEND) &&
			 !(eng.jam.od && eng.jam.mode == ENG_JAM_PLAY))) {
		return; /* nothing being recorded */
	}
	for (int i = 0; i < 100 && !atomic_get(&audio_gone); i++) {
		k_msleep(5);
	}
	if (!atomic_get(&audio_gone)) {
		return;
	}
	eng_jam_end_now(&eng);
	for (int i = 0; i < 64 && eng.jam.mode == ENG_JAM_RECEND && !eng.jam.done; i++) {
		(void)jam_io();
	}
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

/* ---- the boot line: why the device reset before this boot (crashes for the logger) ----
 * The reset the launcher saw (the RAM handoff, best effort) is the one that counts: this app
 * itself always starts from the launcher's soft reset. A crash is DOG (the watchdog: a hang,
 * a starved thread, the Function dead-man) or LOCKUP; SREQ is a soft reset: an exit, or the
 * fatal handler's (a fault: the launcher shows its safe menu). No bit = power on / brownout.
 */
static struct sprl_handoff boot_h;
static bool boot_h_ok;
static char boot_txt[160];

static const char *reset_why(uint32_t r)
{
	return r & SPRL_BOOT_FAULT ? "fault"
	       : r & BIT(1)    ? "watchdog"
	       : r & BIT(3)  ? "lockup"
	       : r & BIT(2)  ? "soft reset (exit or fault)"
	       : r & BIT(0)  ? "reset pin"
	       : r & BIT(16) ? "wake from off"
	       : r & BIT(20) ? "usb wake"
	       : r & ~BIT(18) ? "other"
			      : "power on / brownout";
}

static void boot_note(void)
{
	uint32_t r = sprl_reset_reason();

	boot_h_ok = sprl_handoff_read(&boot_h);
	snprintk(boot_txt, sizeof(boot_txt),
		 "boot reason=%s launcher=0x%08x own=0x%08x (%s) handoff=%u count=%u",
		 reset_why(boot_h_ok ? boot_h.boot_reason : r), boot_h_ok ? boot_h.boot_reason : 0u, r,
		 reset_why(r), boot_h_ok, boot_h_ok ? boot_h.boot_count : 0u);
}

static int sag_txt(char *s, size_t n)
{
	static const char *const name[] = {"t1", "t2", "t3", "t4", "play", "rwd", "fwd", "vol-", "vol+"};

	return snprintk(s, n, "sag key=%s before=%d,%d,%d,%d during=%d,%d,%d,%d",
			name[MIN(sag.key, ARRAY_SIZE(name) - 1)], sag.v[0], sag.v[1], sag.v[2],
			sag.v[3], sag.v[4], sag.v[5], sag.v[6], sag.v[7]);
}

#ifdef CONFIG_ARCH_POSIX
static void sag_say(void)
{
	char s[80];

	(void)sag_txt(s, sizeof(s));
	printk("%s\n", s);
	atomic_set(&sag.busy, 0);
}
#endif

#ifndef CONFIG_ARCH_POSIX

/* ---- the CPU report: once a second on the USB console (README "CPU report") ----
 * The audio thread measures (the DWT cycle counter around eng_render) and hands numbers to a
 * lowest-priority thread that prints them with printk (CONFIG_LOG is off). The CDC ACM console
 * has no flow control: without a host its buffer fills and the rest is dropped, never waited on.
 */
enum { EV_DOWN, EV_UP, EV_COST };
enum { WHY_START, WHY_STALL, WHY_WRITE };
#define REP_EVS  8
#define PR_BASE  32 /* blocks: the baseline before an engage */
#define PR_WAIT  16 /* blocks: its 20 ms fade in (+ a 1/16 beat grid wait) */
#define PR_LEN   64 /* blocks measured */
#define SIG_CHORD BIT(16)
#define SIG_BRAKE BIT(17)
#define SIG_LIVE  BIT(19)
BUILD_ASSERT(ENG_FX_N <= 16, "the report's effect bits");

static struct {
	uint8_t type, sub;
	int16_t a;
	uint32_t b;
} rep_ev[REP_EVS];
static atomic_t rep_head, rep_tail; /* one producer (audio), one consumer (the printer) */
static atomic_t rep_mark;           /* a second's numbers are in rep_s */
static K_SEM_DEFINE(rep_go, 0, 1);
static struct {
	uint32_t mean, peak, model, over, fades, under, werr, restarts, nacks, reads, rerr, rate;
	uint32_t fx, sw;
	uint8_t voices, mac[4], down, lost, gl;
} rep_s;
#ifdef CONFIG_SP1LL_STAGE_PROF
static uint16_t rep_st[ENG_ST_N]; /* the stage profile: cycles a frame over the last second */
static uint16_t rep_sw[ENG_ST_N]; /* and of its dearest block */
/* the last refusal's rule on the `worst` line (nackwhy=): ENG_NK_* */
static const char *const nk_name[ENG_NK_N] = {"none", "cpu", "read", "voice", "song", "full",
					      "busy", "guard", "state", "empty", "range", "app"};

uint32_t eng_stage_now(void)
{
	return DWT->CYCCNT;
}
#endif
static struct {
	uint32_t sum, peak, over, t0, sw;
	uint16_t n;
	uint8_t lost;
} rep_acc;

static void rep_push(uint8_t type, uint8_t sub, int a, uint32_t b)
{
	atomic_val_t h = atomic_get(&rep_head);

	if (h - atomic_get(&rep_tail) >= REP_EVS) {
		rep_acc.lost++;
		return;
	}
	rep_ev[h % REP_EVS].type = type;
	rep_ev[h % REP_EVS].sub = sub;
	rep_ev[h % REP_EVS].a = (int16_t)CLAMP(a, INT16_MIN, INT16_MAX);
	rep_ev[h % REP_EVS].b = b;
	atomic_set(&rep_head, h + 1);
	k_sem_give(&rep_go);
}

/* What runs: the engaged effects (bits 0-13, enum eng_fx_id), a sounding chord, the tape
 * (engine.c TAPE_*: 1-2 brake / start).
 */
static uint32_t rep_sig(void)
{
	uint32_t m = 0;

	for (int id = 0; id < ENG_FX_N; id++) {
		m |= eng.fx[id].tgt >= 0 && eng.fx[id].on ? BIT(id) : 0;
	}
	m |= eng.ch.on && !ch_silent(&eng.ch.dsp) ? SIG_CHORD : 0;
	m |= eng.tape ? SIG_BRAKE : 0;
	m |= eng.lv.vn >= 0 ? SIG_LIVE : 0;
	return m;
}

/* The first engage of each thing: the mean of PR_LEN blocks after its fade in, less the mean
 * of the PR_BASE blocks before it, with nothing else changing meanwhile (else the next engage
 * tries again). Things engaged in the same block are measured together.
 */
static void rep_probe(uint32_t cyc)
{
	static uint32_t ring[PR_BASE], rsum, seen, last, sig0, fresh, base, sum;
	static uint8_t ri, stable, wait, n, sub;
	uint32_t sig = rep_sig();

	if (fresh && sig != sig0) {
		fresh = 0; /* something else changed */
	} else if (fresh && wait) {
		wait--;
	} else if (fresh) {
		sum += cyc;
		if (++n == PR_LEN) {
			rep_push(EV_COST, sub, ((int)(sum / PR_LEN) - (int)base) / ENG_BLOCK, fresh);
			seen |= fresh;
			fresh = 0;
		}
	} else if (sig & ~last & ~seen && stable >= PR_BASE) {
		fresh = sig & ~last & ~seen;
		sig0 = sig;
		base = rsum / PR_BASE;
		wait = PR_WAIT;
		sum = n = 0;
		sub = eng.ch.type;
	}
	stable = sig == last ? MIN(stable + 1, 255) : 0;
	last = sig;
	rsum += cyc - ring[ri];
	ring[ri] = cyc;
	ri = (ri + 1) % PR_BASE;
}

/* Once a block: the second's sums; each second, the report's numbers for the printer. */
static void rep_block(uint32_t cyc, uint32_t sw)
{
	uint32_t now = k_uptime_get_32();

	rep_acc.sum += cyc;
	rep_acc.sw += sw;
	rep_acc.peak = MAX(rep_acc.peak, cyc);
	rep_acc.over += cyc > 64000000u / ENG_RATE * ENG_BLOCK;
	rep_acc.n++;
	rep_probe(cyc);
	if (now - rep_acc.t0 < CONFIG_SP1LL_REPORT_MS || !rep_acc.n) {
		return;
	}
	int budget = ENG_CPU_FRAME * eng.cfg.budget_pct / 100;

	rep_s.mean = rep_acc.sum / rep_acc.n / ENG_BLOCK;
	rep_s.peak = rep_acc.peak / ENG_BLOCK;
	rep_s.sw = rep_acc.sw / rep_acc.n / ENG_BLOCK;
	rep_s.over = rep_acc.over;
	rep_s.model = (uint32_t)(eng_fx_cycles(&eng) + budget - eng_fx_budget(&eng));
	rep_s.fades = eng.cpu_fades;
	rep_s.under = eng.underruns;
	rep_s.werr = sp1ll_diag.write_errors;
	rep_s.restarts = sp1ll_diag.restarts;
	rep_s.nacks = eng.nacks;
	rep_s.reads = sp1ll_diag.reads;
	rep_s.rerr = sp1ll_diag.read_errors;
	rep_s.rate = sp1ll_diag.rate;
	rep_s.fx = rep_sig();
	rep_s.voices = 0;
	for (int i = 0; i < ENG_VOICES; i++) {
		rep_s.voices += eng.voice[i].tl >= 0 && !eng.voice[i].hold;
	}
	for (int i = 0; i < 4; i++) {
		rep_s.mac[i] = (uint8_t)(eng.slot[i].mac.v * 100.0f + 0.5f);
	}
	rep_s.down = stream_down;
	rep_s.lost = rep_acc.lost;
	rep_s.gl = eng.gr.layer; /* the granular mode's layer latched (two Function taps) */
#ifdef CONFIG_SP1LL_STAGE_PROF
	for (int i = 0; i < ENG_ST_N; i++) {
		rep_st[i] = (uint16_t)MIN(eng_stage[i] / rep_acc.n / ENG_BLOCK, UINT16_MAX);
		eng_stage[i] = 0;
		rep_sw[i] = (uint16_t)MIN(eng_stage_worst[i] / ENG_BLOCK, UINT16_MAX);
	}
	eng_stage_worst_sum = 0;
#endif
	rep_acc.sum = rep_acc.peak = rep_acc.over = rep_acc.sw = rep_acc.n = 0;
	rep_acc.t0 = now;
	atomic_set(&rep_mark, 1);
	k_sem_give(&rep_go);
}

/* One line at a time, whole: formatted here, then written to the console in USB packet sized
 * pieces with a pause between them. The CDC ACM class fills one 64 B buffer from the console's
 * byte writes and sends it from a work item 1 ms later; without flow control a longer line
 * written at once loses everything past that buffer (the 0.12-0.13 logs: lines cut short, the
 * next one run into them). Only this thread prints the report; nothing waits for a host.
 *
 * A line is written only to a host that reads: the port open (DTR) for CON_OPEN_MS, otherwise it
 * is dropped whole. With nobody reading the class sends nothing and keeps the first 64 B it is
 * given until the port opens: the kernel's boot banner (40 B) and the first 24 B of the first
 * line, which a logger then got in front of a later line (0.22.0: `boot reason=soft reset (cpu
 * mean=...`). The wait is the class's own after an open (an empty packet, then
 * CONFIG_USBD_CDC_ACM_TX_DELAY_MS, then what it kept: the banner alone).
 */
#define CON_PIECE   60
#define CON_OPEN_MS (CONFIG_USBD_CDC_ACM_TX_DELAY_MS + 200)
static const struct device *const con = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
static char con_buf[256];
static int con_len;

static void con_add(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	int n = vsnprintk(con_buf + con_len, sizeof(con_buf) - 2 - (size_t)con_len, fmt, ap);

	va_end(ap);
	con_len = MIN(con_len + MAX(n, 0), (int)sizeof(con_buf) - 3);
}

static bool con_open(void)
{
	static uint32_t since; /* the uptime the port was seen open, | 1 (0: it is not) */
	uint32_t dtr = 0;

#ifdef CONFIG_SP1LL_USB_AUDIO
	dtr = sp1ll_usb.con;
#else
	(void)uart_line_ctrl_get(con, UART_LINE_CTRL_DTR, &dtr);
#endif
	if (!dtr) {
		since = 0;
	} else if (!since) {
		since = k_uptime_get_32() | 1u;
	}
	return since && k_uptime_get_32() - since >= CON_OPEN_MS;
}

/* The line out, whole, or not at all (false: nobody reads). */
static bool con_end(void)
{
	if (!con_open()) {
		con_len = 0;
		return false;
	}
	con_buf[con_len++] = '\r';
	con_buf[con_len++] = '\n';
	for (int i = 0; i < con_len; i++) {
		if (i && i % CON_PIECE == 0) {
			k_msleep(2); /* the class sends the full buffer meanwhile */
		}
		uart_poll_out(con, (unsigned char)con_buf[i]);
	}
	con_len = 0;
	k_msleep(2);
	return true;
}

static void sag_say(void)
{
	k_sem_give(&rep_go);
}

static void rep_names(uint32_t m, uint8_t sub)
{
	static const char *const fx[ENG_FX_N] = {"f1",	   "f2",   "f3",     "f4",    "fm",
						 "color",  "color2", "verb",   "wah",   "duck",
						 "brep",   "shift",  "shift2", "grain"};
	static const char *const ch[CH_TYPES] = {"pad", "pluck", "slice", "harm", "arp", "sample",
						 "stream"};
	const char *sep = "";

	for (int b = 0; b < 20; b++) {
		if (!(m >> b & 1u)) {
			continue;
		}
		if (b < ENG_FX_N) {
			con_add("%s%s", sep, fx[b]);
		} else if (BIT(b) == SIG_CHORD) {
			con_add("%schord-%s", sep, sub < CH_TYPES ? ch[sub] : "?");
		} else {
			con_add("%s%s", sep, BIT(b) == SIG_BRAKE ? "brake" : "live");
		}
		sep = "+";
	}
}

static void rep_main(void *a, void *b, void *c)
{
	static const char *const why[] = {"start", "stall", "write"};

	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	for (uint32_t reps = 0;;) {
		(void)k_sem_take(&rep_go, K_FOREVER);
		for (atomic_val_t t = atomic_get(&rep_tail); t != atomic_get(&rep_head); t++) {
			const uint8_t type = rep_ev[t % REP_EVS].type, sub = rep_ev[t % REP_EVS].sub;
			const int a = rep_ev[t % REP_EVS].a;
			const uint32_t b = rep_ev[t % REP_EVS].b;

			atomic_set(&rep_tail, t + 1);
			if (type == EV_DOWN) {
				con_add("audio down %s rc=%d", why[MIN(b, 2u)], a);
			} else if (type == EV_UP) {
				con_add("audio up after %u ms, %d tries", b, a);
			} else {
				con_add("cost ");
				rep_names(b, sub);
				con_add(" %d", a);
			}
			con_end();
		}
		if (atomic_get(&sag.busy)) {
			con_len = sag_txt(con_buf, sizeof(con_buf) - 2);
			(void)con_end();
			atomic_set(&sag.busy, 0);
		}
		if (atomic_cas(&rep_mark, 1, 0)) {
			if (reps % 60 == 0) { /* a reader's first line, then once a minute */
				con_add("%s", boot_txt);
				(void)con_end();
			}
			con_add("cpu mean=%u peak=%u model=%u budget=%u over=%u fades=%u underruns=%u "
			       "werr=%u restarts=%u nacks=%u reads=%u rerr=%u rate=%u voices=%u fx=%05x "
			       "macros=%u,%u,%u,%u down=%u lost=%u sw=%u gl=%u lad=%u forced=%u",
			       rep_s.mean, rep_s.peak, rep_s.model,
			       ENG_CPU_FRAME * eng.cfg.budget_pct / 100, rep_s.over, rep_s.fades,
			       rep_s.under, rep_s.werr, rep_s.restarts, rep_s.nacks, rep_s.reads,
			       rep_s.rerr, rep_s.rate, rep_s.voices, rep_s.fx, rep_s.mac[0],
			       rep_s.mac[1], rep_s.mac[2], rep_s.mac[3], rep_s.down, rep_s.lost, rep_s.sw,
			       rep_s.gl, eng.gr.lad, eng.spd_forced);
			reps = con_end() ? reps + 1 : 0; /* nobody read it: the next reader's first */
#ifdef CONFIG_SP1LL_STAGE_PROF
			/* the render by stage, cycles a frame (they add up to mean, less the brackets) */
			con_add("stage ctl=%u voices=%u dec=%u chord=%u slots=%u send=%u master=%u "
				"gwrite=%u bank=%u wash=%u bed=%u up=%u out=%u tail=%u ic=%u",
				rep_st[ENG_ST_CTL], rep_st[ENG_ST_VOICE], rep_st[ENG_ST_DEC],
				rep_st[ENG_ST_CHORD], rep_st[ENG_ST_SLOTS], rep_st[ENG_ST_SEND],
				rep_st[ENG_ST_MASTER], rep_st[ENG_ST_GWRITE], rep_st[ENG_ST_BANK],
				rep_st[ENG_ST_WASH], rep_st[ENG_ST_BED], rep_st[ENG_ST_UP],
				rep_st[ENG_ST_OUT], rep_st[ENG_ST_TAIL],
				(unsigned int)(NRF_NVMC->ICACHECNF & 1u)); /* the instruction cache: on */
			(void)con_end();
			con_add("stagefx f1=%u f2=%u f3=%u f4=%u fm=%u color=%u color2=%u verb=%u wah=%u "
				"duck=%u brep=%u shift=%u shift2=%u grain=%u",
				rep_st[ENG_ST_FX + 0], rep_st[ENG_ST_FX + 1], rep_st[ENG_ST_FX + 2],
				rep_st[ENG_ST_FX + 3], rep_st[ENG_ST_FX + 4], rep_st[ENG_ST_FX + 5],
				rep_st[ENG_ST_FX + 6], rep_st[ENG_ST_FX + 7], rep_st[ENG_ST_FX + 8],
				rep_st[ENG_ST_FX + 9], rep_st[ENG_ST_FX + 10], rep_st[ENG_ST_FX + 11],
				rep_st[ENG_ST_FX + 12], rep_st[ENG_ST_FX + 13]);
			(void)con_end();
			/* the second's dearest block by stage (fx = its effects together) */
			uint32_t wfx = 0;

			for (int i = ENG_ST_FX; i < ENG_ST_N; i++) {
				wfx += rep_sw[i];
			}
			con_add("worst ctl=%u voices=%u dec=%u chord=%u slots=%u send=%u master=%u "
				"gwrite=%u bank=%u wash=%u bed=%u up=%u out=%u tail=%u fx=%u nackat=%u "
				"nackwhy=%s nackask=%u nackwash=%u",
				rep_sw[ENG_ST_CTL], rep_sw[ENG_ST_VOICE], rep_sw[ENG_ST_DEC],
				rep_sw[ENG_ST_CHORD], rep_sw[ENG_ST_SLOTS], rep_sw[ENG_ST_SEND],
				rep_sw[ENG_ST_MASTER], rep_sw[ENG_ST_GWRITE], rep_sw[ENG_ST_BANK],
				rep_sw[ENG_ST_WASH], rep_sw[ENG_ST_BED], rep_sw[ENG_ST_UP],
				rep_sw[ENG_ST_OUT], rep_sw[ENG_ST_TAIL], (unsigned int)wfx,
				(unsigned int)eng.nk.line,
				eng.nk.why < ENG_NK_N ? nk_name[eng.nk.why] : "?", (unsigned int)eng.nk.ask,
				(unsigned int)eng.nk.wash);
			(void)con_end();
#endif
#ifdef CONFIG_SP1LL_USB_AUDIO
			/* while a host's audio stream is open: its own line (the cpu line unchanged) */
			const struct eng_live *L = &eng.lv;

			if (L->want || L->vn >= 0) {
				/* why it is (not) heard: refused (no CPU), open (not cued: nothing
				 * received), cued (received, dropped as idle), wait / run (taken)
				 */
				static const char *const st[] = {"taken", "wait", "run"};

				con_add("usb %s armed=%u slot=%d st=%u fill=%d ppm=%d under=%u stops=%u "
					"resyncs=%u over=%u refused=%u pkts=%u bad=%u midi=%u vol=%d mute=%u "
					"idle=%u",
					!L->armed ? "refused" : L->vn >= 0 ? st[MIN(L->l.st, 2u)]
					: L->cued ? "cued" : "open",
					L->armed, L->vn >= 0 ? L->slot + 1 : 0, L->l.st,
					(int)(L->l.E - L->l.P), (int)(L->l.e * 1e6f), L->l.under, L->l.stops,
					L->l.resyncs, (unsigned)atomic_load(&L->l.in.over), L->refused,
					sp1ll_usb.pkts, sp1ll_usb.bad, sp1ll_usb.midi, sp1ll_usb.vol / 256,
					sp1ll_usb.mute, (unsigned)atomic_load(&L->l.in.idle));
				con_end();
			}
#endif
		}
	}
}
K_THREAD_DEFINE(rep_tid, 1024, rep_main, NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0,
		0);

#endif /* !CONFIG_ARCH_POSIX */

static void render(int16_t *out)
{
#ifndef CONFIG_ARCH_POSIX
	uint32_t t0 = DWT->CYCCNT;
#endif
	if (atomic_cas(&jam_new, 1, 0) && nitems < SPRL_CAT_MAX) { /* listed at once, at the end */
		items[nitems++] = jam_new_it;
		eng_set_list(&eng, items, nitems, eng.cue_idx);
	}
	eng.lv.now = live_now();
#ifdef CONFIG_THREAD_RUNTIME_STATS
	/* the render thread's own cycles (ISRs included); the rest of the wall time went to the
	 * threads above it (the USB stack's cooperative threads)
	 */
	k_thread_runtime_stats_t s0, s1;

	(void)k_thread_runtime_stats_get(k_current_get(), &s0);
#endif
	eng_render(&eng, out);
#ifndef CONFIG_ARCH_POSIX
	uint32_t cyc = DWT->CYCCNT - t0, sw = 0;
#ifdef CONFIG_THREAD_RUNTIME_STATS
	(void)k_thread_runtime_stats_get(k_current_get(), &s1);
	uint32_t own = (uint32_t)(s1.execution_cycles - s0.execution_cycles);

	sw = own < cyc ? cyc - own : 0;
#endif

	rep_block(cyc, sw);
	sp1ll_diag.peak_cycles = MAX(sp1ll_diag.peak_cycles, cyc);
	sp1ll_diag.over_budget += cyc > 64000000u / ENG_RATE * ENG_BLOCK;
	/* the CPU guard: sustained overload (8 blocks over 90 % on average) fades the newest
	 * effect, one per 20 ms fade (eng_guard_step); a single slow block is not one
	 */
	static struct eng_guard guard;

	if (eng_guard_step(&guard, cyc)) {
		post_in((struct eng_ev){.type = ENG_EV_CPU});
	}
#endif
	sp1ll_diag.blocks++;
	sprl_wdt_channel_feed(ch_audio);
}

/* The audio thread (priority 0) renders the next block as soon as the I2S queue has room, so
 * renders slower than real time never let it wait: the system workqueue (keys, the kit's
 * heartbeat), the eMMC thread and the watchdog's channels would starve until the WDT resets
 * the device. After PACE_SPIN blocks in a row without a wait it sleeps 1 ms (the queue holds
 * 4-6 blocks: costs 1 ms of it), so those threads always run.
 */
#define PACE_SPIN 25

static void pace_block(bool waited)
{
	static uint32_t spin;

	spin = waited ? 0 : spin + 1;
	if (spin >= PACE_SPIN) {
		spin = 0;
		k_msleep(1);
	}
}

#ifdef CONFIG_ARCH_POSIX

/* Test hook --sp1ll-stall=from:to (ms of sim time; to 0 = for good): the stream is down
 * then, as on the device after an underrun or a lost frame clock (silence is written).
 */
static char *stall_opt, *slow_opt;

static void stall_args(void)
{
	static struct args_struct_t opts[] = {
		{.option = "sp1ll-stall", .name = "from:to", .type = 's', .dest = &stall_opt,
		 .descript = "test hook: the audio stream is down from..to ms (to 0 = for good)"},
		{.option = "sp1ll-slow", .name = "from:to:us", .type = 's', .dest = &slow_opt,
		 .descript = "test hook: each render takes us more of sim time from..to ms (an "
			     "overload; the stream runs dry as on the device's I2S)"},
		ARG_TABLE_ENDMARKER};

	native_add_command_line_opts(opts);
}
NATIVE_TASK(stall_args, PRE_BOOT_1, 30);

/* native_sim: one block per 2 ms of simulated time, into --sprl-audio=wav. The sim's
 * kernel tick is coarser (10 ms), so each wake renders the blocks that are due.
 */
static int run_audio(void)
{
	static int16_t out[ENG_BLOCK * 2];
	static struct eng_late late;
	int64_t next = k_uptime_get(), from = -1, to = 0, sf = -1, st = 0, sus = 0;
	char *end = stall_opt;

	if (stall_opt) {
		from = strtoll(stall_opt, &end, 10);
		to = *end == ':' ? strtoll(end + 1, NULL, 10) : 0;
	}
	if (slow_opt) {
		sf = strtoll(slow_opt, &end, 10);
		st = *end == ':' ? strtoll(end + 1, &end, 10) : 0;
		sus = *end == ':' ? strtoll(end + 1, NULL, 10) : 0;
	}
	while (!atomic_get(&stopping)) {
		bool waited = true;

		while (next <= k_uptime_get()) {
			bool down = from >= 0 && next >= from && (!to || next < to);
			int64_t now = k_uptime_get();

			if (now - next > 12) { /* the device's I2S queue (6 blocks) ran dry: -EIO */
				sp1ll_diag.write_errors++;
				if (eng_late_step(&late, (uint32_t)now)) {
					post_in((struct eng_ev){.type = ENG_EV_CPU});
				}
				k_msleep(2);  /* the device's down path (render_idle), then a fresh stream: */
				next = k_uptime_get(); /* the lost blocks are gone */
				waited = true;
				continue;
			}
			if (sf >= 0 && now >= sf && now < st) {
				k_busy_wait((uint32_t)sus); /* the render's own time */
			}

			if (down != stream_down) {
				set_down(down);
			}
			live_us = (uint32_t)(next * 1000); /* this block's claim */
			live_host(next);
			midi_host(next);
			render(out);
			if (down) {
				memset(out, 0, sizeof(out));
			}
			sprl_sim_audio(out, ENG_BLOCK);
			next += 2;
			pace_block(waited);
			waited = false;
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

/* The stream stops (an underrun, a write error, no frame clock): dropped, and down until a
 * restart works.
 */
static void stream_stop(int rc, uint32_t why)
{
	(void)i2s_trigger(i2s, I2S_DIR_TX, I2S_TRIGGER_DROP); /* frees the queued blocks */
	sp1ll_diag.status = rc;
	set_down(true);
	rep_push(EV_DOWN, 0, rc, why);
}

/* Down: one block every 2 ms rendered and dropped, so the clock, the keys, stop, power-off and
 * the exit run on; Play blinks after STALL_MS (as long as no restart works).
 */
static void render_idle(int64_t since)
{
	void *blk;

	if (k_mem_slab_alloc(&tx_slab, &blk, K_NO_WAIT) == 0) {
		render(blk);
		k_mem_slab_free(&tx_slab, blk);
	}
	for (int i = 4; i < 8 && k_uptime_get() - since > STALL_MS; i++) {
		eng.led[i] = k_uptime_get_32() % 500 < 250 ? 1023 : 0;
	}
	sprl_wdt_channel_feed(ch_audio);
	k_msleep(2);
}

/* The codecs clock the I2S (target mode). Their setup runs on the workqueue while silence
 * streams; a codec that fails leaves no frame clock (no sound, the controls still work). Never
 * gives up while the app runs: a stream that stops restarts (5 ms, doubling up to RETRY_MS);
 * a restart can only work once the last stop has seen its STOPPED, which needs the clock.
 */
static int run_audio(void)
{
	int rc = sp1_codecs_power_on();
	int64_t last = k_uptime_get(), retry = 0, since = 0;
	uint32_t wait = 5, tries = 0;

	if (rc == 0) {
		k_work_submit(&codec_work);
		rc = begin_stream();
	}
	if (rc) {
		stream_stop(rc, WHY_START);
		since = last;
		retry = last + wait;
	}
	while (!atomic_get(&stopping)) {
		int64_t now = k_uptime_get();
		void *blk;

		if (stream_down) {
			if (now >= retry) {
				rc = begin_stream();
				tries++;
				if (rc == 0) {
					set_down(false);
					sp1ll_diag.restarts++;
					rep_push(EV_UP, 0, (int)tries, (uint32_t)(now - since));
					tries = 0;
					last = now;
					wait = 5;
					continue;
				}
				(void)i2s_trigger(i2s, I2S_DIR_TX, I2S_TRIGGER_DROP); /* what it queued */
				wait = MIN(wait * 2, RETRY_MS);
				retry = now + wait;
			}
			render_idle(since);
			continue;
		}
		sprl_wdt_channel_feed(ch_audio);
		if (now - last > STALL_MS) { /* no frame clock (or every block stuck) */
			stream_stop(-ETIMEDOUT, WHY_STALL);
			since = now;
			retry = now + wait;
			continue;
		}
		bool waited = k_mem_slab_num_free_get(&tx_slab) == 0; /* the queue is full: a wait */

		if (k_mem_slab_alloc(&tx_slab, &blk, K_MSEC(10))) {
			continue;
		}
		render(blk);
		rc = i2s_write(i2s, blk, BLOCK_BYTES);
		if (rc == 0) {
			last = k_uptime_get();
			pace_block(waited);
			continue;
		}
		k_mem_slab_free(&tx_slab, blk);
		sp1ll_diag.write_errors++;
		if (rc != -EAGAIN) {
			/* the driver stopped (-EIO: its queue ran dry, a render came late). Not a
			 * clock fault: restart at the next 2 ms, no backoff; the ENG_LATE_N-th such
			 * stop within ENG_LATE_MS sheds load like the CPU guard (one late block, an
			 * eMMC hiccup, takes nothing away)
			 */
			static struct eng_late late;

			stream_stop(rc, WHY_WRITE);
			if (eng_late_step(&late, (uint32_t)now)) {
				post_in((struct eng_ev){.type = ENG_EV_CPU});
			}
			since = now;
			retry = now + 1; /* the down path first: render_idle sleeps 2 ms */
			wait = 5;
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

/* The tuning record: the compiled defaults (the ladders from the devicetree, rocker_faders
 * from CONFIG_SP1LL_ROCKER_FADERS), then the record over them if it passes. The app only
 * reads it; the installer writes it.
 */
static void tune_defaults(struct sp1ll_tune *t)
{
	sp1ll_tune_default(t);
	ladder_defaults(t);
	t->v[SP1LL_T_ROCKER_FADERS] = IS_ENABLED(CONFIG_SP1LL_ROCKER_FADERS);
}

/* The record over the defaults; the scan already runs on the defaults (the eMMC can take a
 * while with no card, and the controls never wait for it), so it stops for the swap.
 */

static int tune_load(void)
{
	static struct sp1ll_tune t;
	struct k_work_sync sync;
	int n, st;

	tune_defaults(&t);
	/* the app store's window and the jam pool's: the only blocks sp-1ll writes */
	n = no_card ? -EIO
		    : sprl_store_init_win("sp-1ll", pool.lba ? &(const struct sprl_emmc_window){
								pool.lba, pool.len}
							 : NULL);
	win_ok = n == 0;
	if (n) {
		return SP1LL_TUNE_NONE;
	}
	n = sprl_store_load(store_rec, sizeof(store_rec));
	store_ok = n >= 0; /* a read error: never written over */
	store_len = n > 0 ? (size_t)n : 0;
	tune_len = sp1ll_tune_part(store_rec, store_len);
	st = n < 0 ? SP1LL_TUNE_BAD : sp1ll_tune_load(&t, store_rec, store_len);
	if (st != SP1LL_TUNE_NONE) {
		(void)k_work_cancel_delayable_sync(&scan_work, &sync);
		tune = t;
		relad = true;
		k_work_schedule(&scan_work, K_NO_WAIT);
	}
	return st;
}

int main(void)
{
	struct eng_cfg cfg;
	struct eng_song song;

	ch_ctrl = sprl_wdt_channel_add("control", 1000);
	boot_note(); /* before anything writes the handoff block */
#ifdef CONFIG_ARCH_POSIX
	printk("%s\n", boot_txt);
#else
	DCB->DEMCR |= DCB_DEMCR_TRCENA_Msk;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
#endif
#ifdef CONFIG_SP1LL_USB_AUDIO
	int usb_rc = sp1ll_usb_start(); /* the console with it, as early as the backend's was */
#endif
	tune_defaults(&tune);
	k_work_schedule(&scan_work, K_NO_WAIT);
	/* the catalog first: the jam pool's extent is the store's second write window */
	int first = find_songs(&song); /* bounded, feeds the WDT */

	sp1ll_diag.tune = tune_load();
	eng_cfg_default(&cfg);
	sp1ll_tune_cfg(&tune, &cfg);
	cfg.pair_blocks = CONFIG_SPRL_RESTART_PAIR_MS / 2;
	cfg.speed_q16 = CONFIG_SP1LL_SPEED_PCT * 65536u / 100u;
	cfg.jam_loop = true; /* a replayed jam loops, and the hand plays over it */
#ifdef CONFIG_ARCH_POSIX
	cfg.live_hz = 1e6f; /* the sim host's stamps: us */
#endif
	eng_init(&eng, &cfg,
		 &(struct eng_port){.read = port_read, .playing = port_playing,
				    .poweroff = port_poweroff, .jam = port_jam});
	eng.jam.blk = boot_b; /* the start state goes there; the eMMC thread writes it */
	if (sp1ll_diag.tune == SP1LL_TUNE_BAD || sp1ll_diag.tune == SP1LL_TUNE_CLAMPED) {
		eng_nack(&eng); /* flashes once the audio runs */
	}
	atomic_set(&eng_up, 1);
	sprl_exit_enable(true);
#ifdef CONFIG_SP1LL_USB_AUDIO
	if (usb_rc) {
		printk("usb: start failed rc=%d\n", usb_rc);
	}
#endif
	sp1ll_diag.song = first;
	if (win_ok && pool.lba) {
		pool_open();
		pool_recover(); /* a jam the power cut left open */
	}
	jam_items();
	jam_room();
	if (sp1ll_diag.song >= 0) {
		(void)sprl_emmc_set_bus((enum sprl_emmc_bus)tune.v[SP1LL_T_EMMC_BUS]);
		eng_load(&eng, &song);
		eng_set_list(&eng, items, nitems, (uint16_t)sp1ll_diag.song);
		if (set_lba && sprl_song_inside(song_lo, song_hi, set_lba, 1) &&
		    sprl_emmc_read(set_lba, boot_b, 1) == 0) {
			eng_lanes_set(&eng, boot_b); /* admitted against the first song's voices */
			atomic_set(&vroute, eng.cfg.vroute);
		}
	} else {
		sprl_emmc_off(); /* no song: the clock and controls still run, silent */
	}
	if (store_len > tune_len) {
		const uint8_t *d = store_rec + tune_len;

		(void)eng_draws_load(&eng, d, store_len - tune_len);
		/* draws of another set (a new one was uploaded): cleared by the first save */
		draws_stale = store_len >= tune_len + ENG_DRAWS && !memcmp(d, "SLD1", 4) &&
			      le32(d + 4) != eng.set_id;
	}
	ch_audio = sprl_wdt_channel_add("audio", 500);
	ch_emmc = sprl_wdt_channel_add("emmc", 2000);
	k_thread_start(emmc_tid);

	(void)run_audio(); /* returns only for the way out (exit, power-off, restart) */
	atomic_set(&audio_gone, 1); /* the eMMC thread may end a recording now */
#ifndef CONFIG_ARCH_POSIX
	audio_off();
#endif
	k_sem_give(&audio_down);
	k_sleep(K_FOREVER);
	return 0;
}
