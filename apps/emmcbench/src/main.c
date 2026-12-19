/*
 * sp-1ral emmcbench: eMMC read throughput and latency on the SDK driver (sprl/emmc.h). Read
 * only (CONFIG_SPRL_EMMC_WRITE=n), and only inside [8192, area), area = capacity - 64 MiB -
 * 16 MiB: never the stock album header blocks, the mod area, the app store or the library.
 *
 * Modes (CONFIG_EMMCBENCH_MODE_SEC each, 60 s by default), without and then with a synthetic
 * audio load (a preemptible thread above the bench, busy 1.2 ms of every 2 ms):
 *   bit-bang CMD17: sequential, and 8 streams, 1 block per request
 *   SPIM3 at 16 and 32 MHz (CMD23 + CMD18 for > 1 block): sequential with 1/4/8/16/32 blocks
 *   per request; 1..8 streams 100 MiB apart, read round robin, 8 blocks per request
 * Per mode: requests, blocks, blk/s, latency p50/p99/max (k_cycle_get_32, 100 us buckets),
 * the driver's CRC errors / timeouts / stopped bursts / bit-bang fallbacks, unrecovered read
 * errors, and the bench thread's CPU share and CPU time per block. CSV on USB CDC ACM
 * (1209:0005, tools/emmcbench.py); best rate on the LEDs at the end. README.md has the
 * columns and the LED map.
 *
 * Way out: the kit's gestures (Track1+4 exit, Function 3 s power-off, Function dead-man) run
 * on their own threads. The bench checks a stop flag before every request (<= 32 blocks:
 * a few ms on a healthy card); the exit / power-off hooks set it, wait for the loop to park
 * (bounded) and switch the card off. main feeds the WDT channel only from its loop.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/uart.h>
#include <sprl/emmc.h>
#include <sprl/sprl.h>

#define VERSION      "0.1.2"
#define FIRST        8192u                    /* first readable block */
#define LIB_BLOCKS   (64u * 1024u * 1024u / 512u)
#define AREA_BLOCKS  (16u * 1024u * 1024u / 512u)
#define MIN_CAP      (128u * 1024u * 1024u / 512u)
#define STREAM_BASE  16384u
#define STREAM_EXT   (100u * 1024u * 1024u / 512u) /* 100 MiB between streams */
#define MAX_CHUNK    32u
#define BUCKET_US    100u
#define BUCKETS      1000u                    /* 0 .. 100 ms, then the overflow bucket */
#define LOAD_BUSY_US 1200u
#define LOAD_PERIOD_US 2000u

static const struct device *const uart = DEVICE_DT_GET(DT_NODELABEL(board_cdc_acm_uart));
#define LED_SPEC(n) PWM_DT_SPEC_GET(n),
static const struct pwm_dt_spec leds[] = {DT_FOREACH_CHILD(DT_PATH(leds), LED_SPEC)};

struct mode {
	uint8_t bus;     /* enum sprl_emmc_bus */
	uint8_t chunk;   /* blocks per request */
	uint8_t streams; /* 0 = sequential, else round robin over n extents */
	uint8_t load;
};

struct result {
	uint32_t ms, requests, blocks, p50, p99, max, read_errors, cpu_pct, cpu_us_blk;
	struct sprl_emmc_stats st;
};

#define MODES_MAX 64
static struct mode modes[MODES_MAX];
static struct result res[MODES_MAX];
static int nmodes;
static uint32_t cap, area;
static uint8_t buf[MAX_CHUNK * SPRL_EMMC_BLOCK];
static uint32_t hist[BUCKETS + 1];

/* ---- way out ---- */

static atomic_t stop, busy, load_on;

static FUNC_NORETURN void park(void)
{
	atomic_set(&busy, 0);
	for (;;) {
		k_sleep(K_FOREVER);
	}
}

/* Kit end thread: stop the loop between requests, then the card off. */
static void stop_bench(void)
{
	atomic_set(&stop, 1);
	atomic_set(&load_on, 0);
	for (int i = 0; i < 150 && atomic_get(&busy); i++) {
		k_msleep(10);
	}
	sprl_emmc_off();
}

void sprl_on_exit(void)
{
	stop_bench();
}

void sprl_on_poweroff(void)
{
	stop_bench();
}

/* ---- synthetic audio load: busy 1.2 ms per 2 ms block, preemptible, above main ---- */

static void load_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	int64_t next = k_uptime_ticks();

	for (;;) {
		if (!atomic_get(&load_on)) {
			k_msleep(10);
			next = k_uptime_ticks();
			continue;
		}
		k_busy_wait(LOAD_BUSY_US);
		next += k_us_to_ticks_ceil64(LOAD_PERIOD_US);
		k_sleep(K_TIMEOUT_ABS_TICKS(next));
	}
}
K_THREAD_DEFINE(load_tid, 512, load_fn, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, 0);

/* ---- output ---- */

static void leds_bits(uint32_t v, uint32_t div)
{
	for (int i = 0; i < 8; i++) { /* bit 0..3 = Track 1..4, bit 4..7 = Play 1..4 */
		const struct pwm_dt_spec *l = &leds[i < 4 ? 4 + i : i - 4];

		(void)sprl_led_set(l, v >> i & 1 ? l->period / div : 0);
	}
}

/*
 * CSV out, the installer's way: uart_poll_out() on the CDC ACM node with hw-flow-control
 * (app.overlay), so a full TX FIFO blocks instead of dropping. Only the tx thread calls it;
 * main hands lines over through txq and never waits more than OUT_WAIT_MS for one, so a host
 * that holds the port but stops reading cannot stall the bench. No host (DTR low): the line
 * is dropped at once; the tx thread prints the head again when a host attaches.
 */
#define TXQ_LEN     1024
#define OUT_WAIT_MS 500
K_MSGQ_DEFINE(txq, 1, TXQ_LEN, 1);
static char head[320];
static atomic_t head_set, cur_mode;

static bool host(void)
{
	uint32_t dtr = 0;

	return uart_line_ctrl_get(uart, UART_LINE_CTRL_DTR, &dtr) == 0 && dtr;
}

static void put_str(const char *s)
{
	while (*s) {
		uart_poll_out(uart, *s++);
	}
}

static void tx_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	bool was = false;
	char ch, line[64];

	for (;;) {
		bool now = host();

		if (now && !was && atomic_get(&head_set)) {
			snprintf(line, sizeof(line), "\n# attached mode=%d/%d uptime_s=%u\n",
				 (int)atomic_get(&cur_mode), nmodes, k_uptime_seconds());
			put_str(line);
			put_str(head);
		}
		was = now;
		if (k_msgq_get(&txq, &ch, K_MSEC(100)) == 0) {
			uart_poll_out(uart, ch);
		}
	}
}
/* Above main (5) so it drains while main reads, below the audio load (1). */
K_THREAD_DEFINE(tx_tid, 1024, tx_fn, NULL, NULL, NULL, K_PRIO_PREEMPT(4), 0, 0);

/* Room for n bytes in txq; false if no host or not within give_up. Steps <= 5 ms, WDT fed. */
static bool wait_room(uint32_t n, int64_t give_up)
{
	while (k_msgq_num_free_get(&txq) < n) {
		if (!host() || k_uptime_get() >= give_up) {
			return false;
		}
		sprl_wdt_feed();
		if (atomic_get(&stop)) {
			park();
		}
		k_msleep(5);
	}
	return host();
}

/* A whole line or nothing (a cut line would break the host's CSV parse), then let it drain. */
static void out(const char *s)
{
	int64_t give_up = k_uptime_get() + OUT_WAIT_MS;

	if (wait_room(strlen(s), give_up)) {
		while (*s) {
			(void)k_msgq_put(&txq, s++, K_NO_WAIT);
		}
		(void)wait_room(TXQ_LEN, give_up);
	}
}

static const char *const bus_name[] = {"bitbang", "m16", "m32"};
#define COLUMNS                                                                            \
	"mode,bus,chunk,streams,load,secs,requests,blocks,blk_s,kb_s,lat_p50_us,lat_p99_us,"  \
	"lat_max_us,crc_errors,timeouts,burst_aborts,fallbacks,read_errors,cpu_pct,"          \
	"cpu_us_per_blk\n"

static void mode_name(int i, char *s, size_t n)
{
	const struct mode *m = &modes[i];
	char st[8] = "seq";

	if (m->streams) {
		snprintf(st, sizeof(st), "n%u", m->streams);
	}
	snprintf(s, n, "%s-c%u-%s%s", bus_name[m->bus], m->chunk, st, m->load ? "-load" : "");
}

static uint32_t blk_s(const struct result *r)
{
	return r->ms ? (uint32_t)((uint64_t)r->blocks * 1000u / r->ms) : 0;
}

static void print_line(int i)
{
	const struct mode *m = &modes[i];
	const struct result *r = &res[i];
	char name[32], line[256];

	mode_name(i, name, sizeof(name));
	snprintf(line, sizeof(line),
		 "%s,%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u\n", name,
		 bus_name[m->bus], m->chunk, m->streams, m->load, r->ms / 1000, r->requests,
		 r->blocks, blk_s(r), blk_s(r) / 2, r->p50, r->p99, r->max, r->st.crc_errors,
		 r->st.timeouts, r->st.burst_aborts, r->st.fallbacks, r->read_errors, r->cpu_pct,
		 r->cpu_us_blk);
	out(line);
}

static void print_head(void)
{
	out(head);
}

/* ---- bench ---- */

static bool readable(uint32_t lba, uint32_t n)
{
	return n && lba >= FIRST && lba < area && n <= area - lba;
}

static void add_modes(void)
{
	static const uint8_t chunks[] = {1, 4, 8, 16, 32};

	for (uint8_t load = 0; load < 2; load++) {
		modes[nmodes++] = (struct mode){SPRL_EMMC_BITBANG, 1, 0, load};
		modes[nmodes++] = (struct mode){SPRL_EMMC_BITBANG, 1, 8, load};
		for (uint8_t b = SPRL_EMMC_M16; b <= SPRL_EMMC_M32; b++) {
			for (size_t c = 0; c < ARRAY_SIZE(chunks); c++) {
				modes[nmodes++] = (struct mode){b, chunks[c], 0, load};
			}
			for (uint8_t n = 1; n <= 8; n++) {
				modes[nmodes++] = (struct mode){b, 8, n, load};
			}
		}
	}
}
BUILD_ASSERT(2 * (2 + 2 * (5 + 8)) <= MODES_MAX);

static uint32_t pct(uint32_t count, uint32_t p, uint32_t max)
{
	uint32_t want = (count * p + 99) / 100, sum = 0;

	for (uint32_t i = 0; i < BUCKETS; i++) {
		sum += hist[i];
		if (sum >= want) {
			return (i + 1) * BUCKET_US;
		}
	}
	return max;
}

static void run_mode(int i)
{
	const struct mode *m = &modes[i];
	struct result *r = &res[i];
	uint32_t pos[8] = {0};
	uint32_t span = (area - FIRST) / m->chunk * m->chunk, s = 0;
	k_thread_runtime_stats_t st0, st1;

	memset(hist, 0, sizeof(hist));
	if (sprl_emmc_set_bus(m->bus)) {
		r->read_errors = UINT32_MAX; /* bus unavailable: reported, not run */
		return;
	}
	atomic_set(&load_on, m->load);
	sprl_emmc_stats(&r->st, true);
	(void)k_thread_runtime_stats_get(k_current_get(), &st0);
	int64_t t0 = k_uptime_get(), end = t0 + CONFIG_EMMCBENCH_MODE_SEC * 1000;

	while (k_uptime_get() < end) {
		uint32_t lba;

		if (m->streams) {
			lba = STREAM_BASE + s * STREAM_EXT + pos[s];
			pos[s] = (pos[s] + m->chunk) % STREAM_EXT;
			s = (s + 1) % m->streams;
		} else {
			lba = FIRST + pos[0];
			pos[0] = (pos[0] + m->chunk) % span;
		}
		sprl_wdt_feed();
		atomic_set(&busy, 1);
		if (atomic_get(&stop)) {
			park();
		}
		if (!readable(lba, m->chunk)) { /* never issued */
			r->read_errors++;
			atomic_set(&busy, 0);
			continue;
		}
		uint32_t c0 = k_cycle_get_32();
		int err = sprl_emmc_read(lba, buf, m->chunk);
		uint32_t us = k_cyc_to_us_floor32(k_cycle_get_32() - c0);

		atomic_set(&busy, 0);
		r->requests++;
		if (err) {
			r->read_errors++;
		} else {
			r->blocks += m->chunk;
		}
		hist[MIN(us / BUCKET_US, BUCKETS)]++;
		r->max = MAX(r->max, us);
	}
	r->ms = (uint32_t)(k_uptime_get() - t0);
	atomic_set(&load_on, 0);
	(void)k_thread_runtime_stats_get(k_current_get(), &st1);
	uint64_t cpu_us = k_cyc_to_us_floor64(st1.execution_cycles - st0.execution_cycles);

	r->cpu_pct = r->ms ? (uint32_t)(cpu_us / 10u / r->ms) : 0;
	r->cpu_us_blk = r->blocks ? (uint32_t)(cpu_us / r->blocks) : 0;
	r->p50 = pct(r->requests, 50, r->max);
	r->p99 = pct(r->requests, 99, r->max);
	sprl_emmc_stats(&r->st, false);
}

static void report(int best)
{
	char name[32], line[64];

	out("# report\n");
	print_head();
	for (int i = 0; i < nmodes; i++) {
		print_line(i);
	}
	mode_name(best, name, sizeof(name));
	snprintf(line, sizeof(line), "best,%s,%u\nend\n", name, blk_s(&res[best]));
	out(line);
}

int main(void)
{
	int best = 0;

	if (sprl_emmc_init(&cap) || cap <= MIN_CAP) {
		/* No usable card (the emulator has none): Play 1 blinks fast, one line on attach. */
		snprintf(head, sizeof(head), "# sp-1ral emmcbench %s no card\n", VERSION);
		atomic_set(&head_set, 1);
		for (bool on = true;; on = !on) {
			sprl_wdt_feed();
			if (atomic_get(&stop)) {
				park();
			}
			(void)sprl_led_set(&leds[0], on ? leds[0].period / 8 : 0);
			k_msleep(100);
		}
	}
	area = cap - LIB_BLOCKS - AREA_BLOCKS;
	add_modes();
	snprintf(head, sizeof(head),
		 "# sp-1ral emmcbench %s capacity=%u area=%u mode_sec=%d\n" COLUMNS, VERSION, cap,
		 area, CONFIG_EMMCBENCH_MODE_SEC);
	atomic_set(&head_set, 1);
	print_head();
	out("# started\n");
	for (int i = 0; i < nmodes; i++) {
		atomic_set(&cur_mode, i + 1);
		leds_bits(i + 1, 16); /* running: mode number, dim */
		run_mode(i);
		print_line(i);
		if (res[i].read_errors != UINT32_MAX && blk_s(&res[i]) > blk_s(&res[best])) {
			best = i;
		}
	}
	/* Done: best rate / 100 in binary, brighter; the whole report again every 10 s. */
	leds_bits(MIN(blk_s(&res[best]) / 100u, 255u), 4);
	for (;;) {
		report(best);
		for (int t = 0; t < 100; t++) {
			sprl_wdt_feed();
			if (atomic_get(&stop)) {
				park();
			}
			k_msleep(100);
		}
	}
	return 0;
}
