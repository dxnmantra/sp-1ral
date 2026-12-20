/*
 * sp1-sim test app (tests/sim/test_sim.py). Mode from -testargs:
 *   oops  k_oops() -> the sim must exit 13 (FAULT)
 *   emmc  eMMC window checks as the installer sets it (CONTRACTS §4/§6):
 *         all pass -> sprl_exit() (exit 10), any fails -> k_oops() (exit 13)
 *   store=save|load|empty  app store (CONTRACTS §11): save a pattern / load it back / find
 *         nothing; ok -> sprl_exit() (exit 10), else k_oops() (exit 13)
 *   songs read the sp-1ll catalog + songs from emmc.img (CONTRACTS §12), print each song's
 *         crc32, check the installer's two write windows; ok -> exit 10, else 13
 *   rr=X  sprl_reset_reason() == X (hex) -> exit 10, else k_oops() -> 13
 *   hang=T the main loop (channel 0, SPRL_WDT_APP_FEED) stops feeding at T
 *   wqblock / spin / noend: the system workqueue blocks / a cooperative thread spins /
 *         the kit's end thread is suspended (main keeps feeding)
 *   gate  sprl_exit_enable(false) at boot: Track1+Track4 must never exit
 *   defer / deferloop: sprl_deadman_defer() for every key press but Function's / every 1 s
 *         from main, pressed or not (an app that defers by mistake)
 *   none  feeds forever; the bridge reports every decoded key (transport ladder enabled here)
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/input/input.h>
#include <cmdline.h>
#include <sprl/emmc.h>
#include <sprl/sprl.h>
#include <sprl/store.h>
#include <sprl/song.h>
#include <zephyr/sys/crc.h>

#define LIB_START 7602176u                 /* SEC_COUNT 7,733,248 - 64 MiB */
#define WIN_FIRST LIB_START                /* slot 0: lib_start */
#define WIN_COUNT (64u * 2048u)            /* 64 slots of 1 MiB, to the card's end */

/* -testargs word: argument matching `a` (exact, or "a=..." when a ends in '='), or NULL */
static const char *arg(const char *a)
{
	int argc;
	char **argv;
	size_t n = strlen(a);

	native_get_test_cmd_line_args(&argc, &argv);
	for (int i = 0; i < argc; i++) {
		if (a[n - 1] == '=' ? !strncmp(argv[i], a, n) : !strcmp(argv[i], a)) {
			return argv[i] + (a[n - 1] == '=' ? n : 0);
		}
	}
	return NULL;
}

/* store=save|load|empty: the app store (sprl/store.h) as "sim-test", a 5000-byte pattern */
static bool store_checks(const char *mode)
{
	static uint8_t b[5000], got[SPRL_STORE_MAX];

	for (size_t i = 0; i < sizeof(b); i++) {
		b[i] = (uint8_t)(i * 7u + 3u);
	}
	if (sprl_store_init("sim-test")) {
		return false;
	}
	if (!strcmp(mode, "save")) {
		return sprl_store_save(b, sizeof(b), INT64_MAX) == 0;
	}
	int n = sprl_store_load(got, sizeof(got));

	return !strcmp(mode, "empty") ? n == 0
				      : n == sizeof(b) && !memcmp(got, b, sizeof(b));
}

static bool emmc_checks(void)
{
	static uint8_t b[2 * SPRL_EMMC_BLOCK];
	uint32_t blocks = 0;

	memset(b, 0xA5, sizeof(b));
	bool ok = sprl_emmc_init(&blocks) == 0 && blocks == 7733248u &&
		  sprl_emmc_write(WIN_FIRST, b, 1) == -EPERM && /* no window yet */
		  sprl_emmc_set_write_window(WIN_FIRST, WIN_COUNT) == 0 &&
		  sprl_emmc_set_write_window(0, 1) == -EALREADY &&
		  sprl_emmc_write(WIN_FIRST, b, 1) == 0 &&
		  sprl_emmc_write(WIN_FIRST - 1, b, 1) == -EPERM &&
		  sprl_emmc_write(WIN_FIRST + WIN_COUNT - 1, b, 2) == -EPERM &&
		  sprl_emmc_write(0, b, 1) == -EPERM;

	memset(b, 0, sizeof(b));
	return ok && sprl_emmc_read(WIN_FIRST, b, 1) == 0 && b[0] == 0xA5 &&
	       b[SPRL_EMMC_BLOCK - 1] == 0xA5;
}

/* songs: read the sp-1ll catalog (CONTRACTS §12) that tools/sprl_song.py sim-put wrote into
 * emmc.img, check every song header and print "song <i> <uid> <crc32 of the song>"; then the
 * installer's two write windows: song data writable, the guard and [0, 8192) refused.
 */
static bool song_checks(void)
{
	static uint8_t b[32 * SPRL_EMMC_BLOCK];
	struct sprl_cat_hdr h, best = {0};
	struct sprl_cat_entry e;
	uint32_t blocks = 0, end;
	int active = -1;

	if (sprl_emmc_init(&blocks) || !(end = sprl_song_data_end(blocks))) {
		return false;
	}
	for (int c = 0; c < 2; c++) {
		uint32_t base = SPRL_SONG_CAT + c * SPRL_SONG_CAT_COPY;

		if (sprl_emmc_read(base, b, 1)) {
			return false;
		}
		memcpy(&h, b, sizeof(h));
		if (!sprl_cat_hdr_ok(&h, crc32_ieee(b, offsetof(struct sprl_cat_hdr, hdr_crc)), end) ||
		    (h.count && sprl_emmc_read(base + 1, b, (h.count * 64 + 511) / 512)) ||
		    crc32_ieee(b, h.count * 64) != h.entries_crc) {
			continue;
		}
		if (active < 0 || sprl_cat_newer(h.seq, best.seq)) {
			active = c;
			best = h;
		}
	}
	if (active < 0) {
		return false;
	}
	printk("catalog %d seq %u count %u\n", active, best.seq, best.count);
	for (uint32_t i = 0; i < best.count; i++) {
		uint32_t base = SPRL_SONG_CAT + active * SPRL_SONG_CAT_COPY, crc = 0;

		if (sprl_emmc_read(base + 1 + i * 64 / 512, b, 1)) {
			return false;
		}
		memcpy(&e, b + i * 64 % 512, sizeof(e));
		if (!sprl_cat_entry_ok(&e, end) || sprl_emmc_read(e.start, b, 1)) {
			return false;
		}
		const struct sprl_song_hdr *sh = (const void *)b;

		if (!sprl_song_hdr_ok(sh, crc32_ieee(b, 508), e.len) || crc32_ieee(b, 508) != e.uid) {
			return false;
		}
		for (uint32_t o = 0; o < e.len; o += 32) {
			uint32_t k = MIN(32u, e.len - o);

			if (sprl_emmc_read(e.start + o, b, k)) { /* multi-block, like the engine */
				return false;
			}
			crc = crc32_ieee_update(crc, b, k * SPRL_EMMC_BLOCK);
		}
		printk("song %u %08x %08x\n", i, e.uid, crc);
	}
	const struct sprl_emmc_window w[2] = {{LIB_START - 15 * 2048, 79 * 2048},
					      {SPRL_SONG_CAT, end - SPRL_SONG_CAT}};

	memset(b, 0x5A, SPRL_EMMC_BLOCK);
	return sprl_emmc_set_write_windows(w, 2) == 0 && sprl_emmc_write(end - 1, b, 1) == 0 &&
	       sprl_emmc_write(end, b, 1) == -EPERM && sprl_emmc_write(8191, b, 1) == -EPERM &&
	       sprl_emmc_write(end - 1, b, 2) == -EPERM;
}

/* wqblock: a system workqueue item that never returns */
static void block_fn(struct k_work *w)
{
	static K_SEM_DEFINE(never, 0, 1);

	ARG_UNUSED(w);
	k_sem_take(&never, K_FOREVER);
}
static K_WORK_DEFINE(block_work, block_fn);

/* spin: a cooperative thread busy forever from 1 s on (k_busy_wait advances sim time) */
static K_THREAD_STACK_DEFINE(spin_stack, 1024);
static struct k_thread spin_thread;
static void spin_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	for (;;) {
		k_busy_wait(1000);
	}
}

extern const k_tid_t sprl_end_tid; /* noend: the kit's end thread, suspended */

static bool defer_keys; /* defer */
static void on_key(struct input_event *evt, void *user)
{
	ARG_UNUSED(user);
	if (defer_keys && evt->type == INPUT_EV_KEY && evt->value && evt->code != INPUT_KEY_MENU) {
		sprl_deadman_defer();
	}
}
INPUT_CALLBACK_DEFINE(NULL, on_key, NULL);

int main(void)
{
	const char *rr = arg("rr=");

	if (rr) {
		if (sprl_reset_reason() != strtoul(rr, NULL, 16)) {
			k_oops();
		}
		sprl_exit();
	}
	if (arg("oops")) {
		k_oops();
	}
	if (arg("emmc")) {
		if (!emmc_checks()) {
			k_oops();
		}
		sprl_exit();
	}
	if (arg("songs")) {
		if (!song_checks()) {
			k_oops();
		}
		sprl_exit();
	}
	if (arg("store=")) {
		if (!store_checks(arg("store="))) {
			k_oops();
		}
		sprl_exit();
	}

	if (arg("wqblock")) {
		k_work_submit(&block_work);
	}
	if (arg("spin")) {
		k_thread_create(&spin_thread, spin_stack, K_THREAD_STACK_SIZEOF(spin_stack),
				spin_fn, NULL, NULL, NULL, K_PRIO_COOP(2), 0, K_MSEC(1000));
	}
	if (arg("noend")) {
		k_thread_suspend(sprl_end_tid);
	}
	if (arg("gate")) {
		sprl_exit_enable(false);
	}

	defer_keys = arg("defer") != NULL;

	/* Channel 0 like apps/engine: feed every 1 s; hang=T stops feeding at sim time T. */
	const char *hang = arg("hang=");
	int64_t stop = hang ? strtoll(hang, NULL, 10) : INT64_MAX;

	while (k_uptime_get() < stop) {
		sprl_wdt_feed();
		if (arg("deferloop")) {
			sprl_deadman_defer();
		}
		k_msleep(1000);
	}
	k_sleep(K_FOREVER);
	return 0;
}
