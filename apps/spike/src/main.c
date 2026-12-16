/*
 * sp-1ral spike: day-1 probes for a real SP-1 (the questions in
 * apps/spike/LOG-TEMPLATE.md "Conclusions"). Shell over USB CDC ACM
 * (1209:0005). Board sp1 + -S sp1-standalone: linked at 0x20000, started by the TE bootloader.
 *
 *   spike all         every read-only probe in one block (alias: report)
 *   spike t0          T0+T8: registers at the reset vector, before Zephyr init
 *   spike selfwrite   T1 (S1+S2): marker into 3 pages of THIS image      [writes own flash]
 *   spike ramfill     T2: pattern into all RAM outside the image          [writes free RAM]
 *   spike ramcheck    T2+T3: which RAM ranges and GPREGRET2 survived the last reset
 *   spike reboot      soft reset (SREQ)          } each stamps GPREGRET2 with its reset type
 *   spike wdtreset    stop feeding -> WDT reset  } (0xC1/0xC2/0xC3) for ramcheck
 *   spike off         SYSTEM_OFF                 }
 *   spike ff000 [full] T4: page 0xFF000 (+0xFE000, +0x2F000 lstate) summary; full = hex of
 *                      0xFF000's non-FF lines
 *   spike uicr        T5: NFCPINS, APPROTECT, ACL, FICR variant
 *   spike boottiming  T6: ladder + Function settle times from this boot
 *   spike emmc        T7: eMMC init, SEC_COUNT, block 0 (read only)
 *   spike adc         live ladders for 10 s
 *
 * Never writes: flash outside this image (so never below 0x20000, never 0xFF000), GPREGRET,
 * UICR, the eMMC (CONFIG_SPRL_EMMC_WRITE=n: no write path is linked).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/shell/shell.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/led.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/reboot.h>
#include <hal/nrf_gpio.h>
#include <hal/nrf_wdt.h>
#include <nrfx_nvmc.h>
#include <sprl/emmc.h>
#include <sprl/sprl.h>
#include <stdlib.h>
#include <string.h>

BUILD_ASSERT(DT_REG_ADDR(DT_CHOSEN(zephyr_code_partition)) == 0x20000,
	     "build with -S sp1-standalone: the TE bootloader only starts 0x20000");
BUILD_ASSERT(!IS_ENABLED(CONFIG_SPRL_EMMC_WRITE), "the spike never writes the eMMC");
BUILD_ASSERT(IS_ENABLED(CONFIG_SPRL_WDT_APP_FEED), "wdtreset must own the feeding");
/* Else reset.S zeroes CONTROL before the T0 hook sees it. */
BUILD_ASSERT(!IS_ENABLED(CONFIG_INIT_ARCH_HW_AT_BOOT));

/* GPREGRET2 codes, spike only: 0xC0-0xC3 collide with nothing in CONTRACTS §2a (0x00,
 * 0x5A-0x5D, BOOT_SLOT 0x80-0x9F and 0xD0-0xEF, sprl_gpregret2_slot() in sprl/abi.h) nor the other firmwares' 0x3F 0x41 0x49 0x4D 0x53 0x6D 0xA4-0xAA
 * 0xB0-0xB5 (CONTRACTS §2a). Cleared at boot (only these) after T0 read them.
 */
#define GPR2_FILLED 0xC0 /* ramfill done, no spike reset command yet */
#define GPR2_SREQ   0xC1 /* spike reboot */
#define GPR2_WDT    0xC2 /* spike wdtreset */
#define GPR2_OFF    0xC3 /* spike off */

/* ---------------- T0: reset-vector snapshot (src/t0.S) ---------------- */

enum {
	R_RESETREAS, R_GPREGRET, R_GPREGRET2,
	R_LFCLKSTAT, R_LFCLKSRC, R_LFCLKSRCCOPY, R_HFCLKSTAT,
	R_WDT_RUN, R_WDT_CRV, R_WDT_RREN, R_WDT_CONFIG,
	R_SAADC_EN, R_SAADC_PTR, R_SAADC_PSELP0, R_SAADC_PSELP1, R_PWM2_EN, R_PWM3_EN,
	R_P1_OUT, R_P1_DIR, R_P0_CNF27, R_VTOR,
	R_COUNT
};

struct t0_reg {
	const char *name;
	const volatile uint32_t *addr;
};

/* Read in this order by t0.S. Addresses from the MDK [hal_nordic nrfx/bsp/stable/mdk/nrf52/
 * nrf52840/nrf52840.h NRF_*_Type + NRF_*_BASE] and CMSIS [core_cm4.h SCB_Type].
 */
const struct t0_reg t0_regs[R_COUNT + 1] = {
	[R_RESETREAS] = {"RESETREAS", &NRF_POWER->RESETREAS},
	[R_GPREGRET] = {"GPREGRET", &NRF_POWER->GPREGRET},
	[R_GPREGRET2] = {"GPREGRET2", &NRF_POWER->GPREGRET2},
	[R_LFCLKSTAT] = {"LFCLKSTAT", &NRF_CLOCK->LFCLKSTAT},
	[R_LFCLKSRC] = {"LFCLKSRC", &NRF_CLOCK->LFCLKSRC},
	[R_LFCLKSRCCOPY] = {"LFCLKSRCCOPY", &NRF_CLOCK->LFCLKSRCCOPY},
	[R_HFCLKSTAT] = {"HFCLKSTAT", &NRF_CLOCK->HFCLKSTAT},
	[R_WDT_RUN] = {"WDT.RUNSTATUS", &NRF_WDT->RUNSTATUS},
	[R_WDT_CRV] = {"WDT.CRV", &NRF_WDT->CRV},
	[R_WDT_RREN] = {"WDT.RREN", &NRF_WDT->RREN},
	[R_WDT_CONFIG] = {"WDT.CONFIG", &NRF_WDT->CONFIG},
	[R_SAADC_EN] = {"SAADC.ENABLE", &NRF_SAADC->ENABLE},
	[R_SAADC_PTR] = {"SAADC.RESULT.PTR", &NRF_SAADC->RESULT.PTR},
	[R_SAADC_PSELP0] = {"SAADC.CH0.PSELP", &NRF_SAADC->CH[0].PSELP},
	[R_SAADC_PSELP1] = {"SAADC.CH1.PSELP", &NRF_SAADC->CH[1].PSELP},
	[R_PWM2_EN] = {"PWM2.ENABLE", &NRF_PWM2->ENABLE},
	[R_PWM3_EN] = {"PWM3.ENABLE", &NRF_PWM3->ENABLE},
	[R_P1_OUT] = {"P1.OUT", &NRF_P1->OUT},
	[R_P1_DIR] = {"P1.DIR", &NRF_P1->DIR},
	[R_P0_CNF27] = {"P0.PIN_CNF27", &NRF_P0->PIN_CNF[27]},
	[R_VTOR] = {"VTOR", &SCB->VTOR},
	[R_COUNT] = {NULL, NULL},
};

#define T0_MAGIC 0x4B4F3054U /* "T0OK", = t0.S */
struct t0_raw {
	uint32_t magic, msp, control;
	uint32_t v[R_COUNT];
};
struct t0_raw t0_raw __noinit; /* written by t0.S before RAM init; .noinit is never initialized */
BUILD_ASSERT(offsetof(struct t0_raw, msp) == 4 && offsetof(struct t0_raw, control) == 8 &&
	     offsetof(struct t0_raw, v) == 12 && sizeof(struct t0_reg) == 8 &&
	     offsetof(struct t0_reg, addr) == 4, "t0.S offsets");
static bool t0_ok;

#define T0(r) (t0_raw.v[r])

/* ---------------- T6: boot timing (runs at EARLY init) ---------------- */

#define T6_MS  500
#define T6_TOL 15 /* raw counts: a stable code stays within ±15 raw */
static int16_t t6_tr[T6_MS], t6_vo[T6_MS];
static uint8_t t6_fn[T6_MS];

#define BTN_COM NRF_GPIO_PIN_MAP(1, 10) /* ladders' rail [research S4: feldd controls.c:6-7] */
#define FN_PIN  NRF_GPIO_PIN_MAP(0, 27) /* Function, active low, pull-up [research S4] */

/* One scan of CH0 (AIN0 tracks) + CH1 (AIN1 transport). Bounded waits. */
static void saadc_scan(int16_t res[2])
{
	res[0] = res[1] = -1;
	NRF_SAADC->RESULT.PTR = (uint32_t)res;
	NRF_SAADC->RESULT.MAXCNT = 2;
	NRF_SAADC->EVENTS_STARTED = 0;
	NRF_SAADC->TASKS_START = 1;
	for (int i = 0; i < 200 && !NRF_SAADC->EVENTS_STARTED; i++) {
		k_busy_wait(1);
	}
	NRF_SAADC->EVENTS_END = 0;
	NRF_SAADC->TASKS_SAMPLE = 1;
	for (int i = 0; i < 200 && !NRF_SAADC->EVENTS_END; i++) {
		k_busy_wait(1);
	}
}

static void saadc_stop(void)
{
	NRF_SAADC->EVENTS_STOPPED = 0;
	NRF_SAADC->TASKS_STOP = 1;
	for (int i = 0; i < 200 && !NRF_SAADC->EVENTS_STOPPED; i++) {
		k_busy_wait(1);
	}
}

/* Raw SAADC, same settings as sdk sp1.dts channel@0/1 (what the launcher's adc-keys use):
 * gain 1/4, ref VDD/4, tacq 3 us, 12 bit, no oversampling [MDK nrf52840_bitfields.h SAADC_*].
 * k_busy_wait is safe this early: arch_busy_wait = nrfx_coredep_delay_us, a cycle loop
 * [zephyr soc/nordic/nrf52/soc.c; CONFIG_ARCH_HAS_CUSTOM_BUSY_WAIT=y], no sys clock needed.
 */
static void boot_timing(void)
{
	nrf_gpio_pin_set(BTN_COM);
	nrf_gpio_cfg_output(BTN_COM);
	nrf_gpio_cfg_input(FN_PIN, NRF_GPIO_PIN_PULLUP);

	if (NRF_SAADC->ENABLE) {
		saadc_stop(); /* whatever the bootloader left running */
	}
	const uint32_t cfg = (SAADC_CH_CONFIG_GAIN_Gain1_4 << SAADC_CH_CONFIG_GAIN_Pos) |
			     (SAADC_CH_CONFIG_REFSEL_VDD1_4 << SAADC_CH_CONFIG_REFSEL_Pos) |
			     (SAADC_CH_CONFIG_TACQ_3us << SAADC_CH_CONFIG_TACQ_Pos);
	for (int c = 0; c < 8; c++) {
		NRF_SAADC->CH[c].PSELP = SAADC_CH_PSELP_PSELP_NC;
	}
	NRF_SAADC->RESOLUTION = SAADC_RESOLUTION_VAL_12bit;
	NRF_SAADC->OVERSAMPLE = 0;
	NRF_SAADC->CH[0].CONFIG = cfg;
	NRF_SAADC->CH[0].PSELN = SAADC_CH_PSELN_PSELN_NC;
	NRF_SAADC->CH[0].PSELP = SAADC_CH_PSELP_PSELP_AnalogInput0;
	NRF_SAADC->CH[1].CONFIG = cfg;
	NRF_SAADC->CH[1].PSELN = SAADC_CH_PSELN_PSELN_NC;
	NRF_SAADC->CH[1].PSELP = SAADC_CH_PSELP_PSELP_AnalogInput1;
	NRF_SAADC->ENABLE = 1;

	for (int i = 0; i < T6_MS; i++) {
		int16_t r[2];

		sprl_wdt_feed();
		saadc_scan(r);
		t6_tr[i] = r[0];
		t6_vo[i] = r[1];
		t6_fn[i] = nrf_gpio_pin_read(FN_PIN);
		k_busy_wait(1000);
	}
	saadc_stop();
	NRF_SAADC->CH[0].PSELP = SAADC_CH_PSELP_PSELP_NC;
	NRF_SAADC->CH[1].PSELP = SAADC_CH_PSELP_PSELP_NC;
	NRF_SAADC->ENABLE = T0(R_SAADC_EN); /* as found; Zephyr's ADC driver sets its own later */
}

/* First init level: right after RAM init, before soc/board hooks and every driver. */
static int early(void)
{
	t0_ok = t0_raw.magic == T0_MAGIC;
	t0_raw.magic = 0; /* a later boot without the hook can't pass off stale values */
	/* Only a validated T0 copy; without it t0_raw is stale/random SRAM */
	if (t0_ok && T0(R_GPREGRET2) >= GPR2_FILLED && T0(R_GPREGRET2) <= GPR2_OFF) {
		NRF_POWER->GPREGRET2 = 0; /* only our own codes */
	}
	boot_timing();
	return 0;
}
SYS_INIT(early, EARLY, 1); /* after the SDK's unplug-wake check (EARLY 0) */

/* ---------------- WDT ---------------- */

static void wdt_tick(struct k_timer *t)
{
	sprl_wdt_feed();
}
K_TIMER_DEFINE(wdt_timer, wdt_tick, NULL);

/* ---------------- T0 / T8 print ---------------- */

static const struct {
	uint32_t msk;
	const char *name;
} rr_bits[] = {
	{POWER_RESETREAS_RESETPIN_Msk, "RESETPIN"}, {POWER_RESETREAS_DOG_Msk, "DOG"},
	{POWER_RESETREAS_SREQ_Msk, "SREQ"},	    {POWER_RESETREAS_LOCKUP_Msk, "LOCKUP"},
	{POWER_RESETREAS_OFF_Msk, "OFF"},	    {POWER_RESETREAS_LPCOMP_Msk, "LPCOMP"},
	{POWER_RESETREAS_DIF_Msk, "DIF"},	    {POWER_RESETREAS_NFC_Msk, "NFC"},
	{POWER_RESETREAS_VBUS_Msk, "VBUS"},
};

static void print_rr(const struct shell *sh, const char *pre, uint32_t rr)
{
	char s[64] = "";

	for (size_t i = 0; i < ARRAY_SIZE(rr_bits); i++) {
		if (rr & rr_bits[i].msk) {
			strcat(s, " ");
			strcat(s, rr_bits[i].name);
		}
	}
	shell_print(sh, "%sRESETREAS=%08x [%s ]", pre, rr, s);
}

static const char *const lfsrc[] = {"RC", "Xtal", "Synth", "?"};

static int cmd_t0(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t rr = T0(R_RESETREAS);

	shell_print(sh, "T0 spike built " __DATE__ " " __TIME__); /* which build is on the device */
	shell_print(sh, "T0 hook=%s MSP=%08x (vector[0]=%08x) CONTROL=%x", t0_ok ? "ok" : "MISSING",
		    t0_raw.msp, *(const uint32_t *)0x20000, t0_raw.control);
	for (int i = 0; i < R_COUNT; i += 4) {
		char line[128];
		int n = 0;

		for (int j = i; j < MIN(i + 4, R_COUNT); j++) {
			n += snprintk(line + n, sizeof(line) - n, " %s=%08x", t0_regs[j].name, T0(j));
		}
		shell_print(sh, "T0%s", line);
	}
	/* LF clock [MDK CLOCK_LFCLKSTAT_*, CLOCK_LFCLKSRC_SRC_*, CLOCK_HFCLKSTAT_*] */
	shell_print(sh, "LFCLK %s src=%s (LFCLKSRC=%s, SRCCOPY=%s) | HFCLK %s src=%s",
		    (T0(R_LFCLKSTAT) & CLOCK_LFCLKSTAT_STATE_Msk) ? "RUNNING" : "stopped",
		    lfsrc[T0(R_LFCLKSTAT) & CLOCK_LFCLKSTAT_SRC_Msk],
		    lfsrc[T0(R_LFCLKSRC) & CLOCK_LFCLKSRC_SRC_Msk],
		    lfsrc[T0(R_LFCLKSRCCOPY) & CLOCK_LFCLKSRCCOPY_SRC_Msk],
		    (T0(R_HFCLKSTAT) & CLOCK_HFCLKSTAT_STATE_Msk) ? "running" : "stopped",
		    (T0(R_HFCLKSTAT) & CLOCK_HFCLKSTAT_SRC_Msk) ? "Xtal" : "RC");
	shell_print(sh, "T0 WDT run=%u CRV=%u (%u ms) RREN=%02x CONFIG=%x (bit0 run-in-sleep) | "
			"P1.10 DIR=%u OUT=%u",
		    T0(R_WDT_RUN) & 1, T0(R_WDT_CRV),
		    (uint32_t)((uint64_t)T0(R_WDT_CRV) * 1000 / 32768), T0(R_WDT_RREN),
		    T0(R_WDT_CONFIG), (T0(R_P1_DIR) >> 10) & 1, (T0(R_P1_OUT) >> 10) & 1);
	print_rr(sh, "T8 ", rr);
	/* VBUS wake [MDK POWER_RESETREAS_*: OFF = GPIO wake, VBUS = VBUS rising, DIF = debug] */
	shell_print(sh, "T8 VBUS=%u OFF=%u DIF=%u SREQ=%u DOG=%u -> %s",
		    !!(rr & POWER_RESETREAS_VBUS_Msk), !!(rr & POWER_RESETREAS_OFF_Msk),
		    !!(rr & POWER_RESETREAS_DIF_Msk), !!(rr & POWER_RESETREAS_SREQ_Msk),
		    !!(rr & POWER_RESETREAS_DOG_Msk),
		    (rr & POWER_RESETREAS_VBUS_Msk) && !(rr & POWER_RESETREAS_OFF_Msk)
			    ? "USB-plug wake: launcher charge-standby gate WOULD fire"
		    : (rr & POWER_RESETREAS_OFF_Msk) ? "GPIO (Function) wake from SYSTEM_OFF"
		    : rr ? "reset, not a SYSTEM_OFF wake"
			 : "0: power-on reset, or something cleared it (bootloader?)");
	shell_print(sh, "T0 GPREGRET=%02x GPREGRET2=%02x", T0(R_GPREGRET), T0(R_GPREGRET2));
	return 0;
}

/* ---------------- T1: S1+S2 self-write ---------------- */

#define MAGIC_ORIG 0x4749524FU /* "ORIG" as flashed */
#define MAGIC_MOD  0x31444F4DU /* "MOD1" after selfwrite */
#define PAGE       4096U

struct mark_page {
	uint32_t magic;
	uint8_t pad[PAGE - 4];
};
/* volatile: the compiler must not fold the initializers; flash changes under us. */
/* First page after the vector table (src/first_page.ld, ROM_START). */
static const volatile struct mark_page first_page
	__aligned(PAGE) __used __attribute__((section(".spike_first_page"))) = {.magic = MAGIC_ORIG};
/* Middle of the image: .rodata. */
static const volatile struct mark_page mid_page __aligned(PAGE) = {.magic = MAGIC_ORIG};
/* Image tail: a whole marker page placed after the .data load image, the last
 * thing in ROM before Zephyr's 4-byte .last_section (src/last_page.ld, SECTIONS). No code,
 * no .data initializers, no tables share it, so a cut erase only loses the marker.
 */
static const volatile struct mark_page last_page
	__aligned(PAGE) __used __attribute__((section(".spike_last_page"))) = {.magic = MAGIC_ORIG};
static bool wrote_this_boot;

static uintptr_t img_end(void)
{
	return (uintptr_t)__rom_region_start + (uintptr_t)_flash_used;
}

static const char *mark_name(uint32_t m)
{
	return m == MAGIC_ORIG ? "ORIG" : m == MAGIC_MOD ? "MOD1" : "????";
}

static bool any_mod(void)
{
	return first_page.magic == MAGIC_MOD || mid_page.magic == MAGIC_MOD ||
	       last_page.magic == MAGIC_MOD;
}

static void t1_print(const struct shell *sh)
{
	shell_print(sh, "T1 image %08x-%08x (last page %08x)", (uint32_t)(uintptr_t)__rom_region_start,
		    (uint32_t)img_end(), (uint32_t)((img_end() - 1) & ~(PAGE - 1)));
	shell_print(sh, "T1 first @%08x %s | mid @%08x %s | tail @%08x %s",
		    (uint32_t)(uintptr_t)&first_page, mark_name(first_page.magic),
		    (uint32_t)(uintptr_t)&mid_page, mark_name(mid_page.magic),
		    (uint32_t)(uintptr_t)&last_page, mark_name(last_page.magic));
	if (wrote_this_boot) {
		shell_print(sh, "T1 selfwrite ran in this boot: 'spike reboot' first, then read T1");
	} else if (any_mod()) {
		shell_print(sh, "T1 -> S1 PASS: the TE bootloader started an image changed after it "
				"flashed it (MOD1 above)");
	}
}

static uint32_t pagebuf[PAGE / 4];

/* Read-modify-write one word. The only flash writer in the spike. */
static int patch_word(uintptr_t addr, uint32_t val)
{
	uintptr_t page = addr & ~(PAGE - 1);

	/* Brick lines: pages of THIS image only (so never < 0x20000, never 0xFF000). */
	if (page < 0x20000 || page < (uintptr_t)__rom_region_start || page >= img_end() ||
	    page >= 0xFD000) {
		return -EPERM;
	}
	/* Only the three marker pages: each is a whole page-aligned struct, so nothing else
	 * (code, .data initializers, tables) lives on a page we erase.
	 */
	if (page != (uintptr_t)&first_page && page != (uintptr_t)&mid_page &&
	    page != (uintptr_t)&last_page) {
		return -EFAULT;
	}
	memcpy(pagebuf, (const void *)page, PAGE);
	pagebuf[(addr - page) / 4] = val;

	/* Locked so no ISR reads this page while it is blank (~85 ms erase + ~42 ms write). */
	unsigned int key = irq_lock();
	int err;

	sprl_wdt_feed();
	err = nrfx_nvmc_page_erase(page);
	if (!err) {
		nrfx_nvmc_words_write(page, pagebuf, PAGE / 4);
	}
	irq_unlock(key);
	sprl_wdt_feed();
	if (err) {
		return err;
	}
	return memcmp((const void *)page, pagebuf, PAGE) ? -EIO : 0;
}

static int cmd_selfwrite(const struct shell *sh, size_t argc, char **argv)
{
	const struct {
		const char *name;
		uintptr_t addr;
	} m[] = {
		{"first", (uintptr_t)&first_page.magic},
		{"mid", (uintptr_t)&mid_page.magic},
		{"tail", (uintptr_t)&last_page.magic},
	};

	wrote_this_boot = true;
	for (size_t i = 0; i < ARRAY_SIZE(m); i++) {
		int err = patch_word(m[i].addr, MAGIC_MOD);

		shell_print(sh, "T1 S2 %-5s page %08x word %08x: err=%d readback=%s -> %s", m[i].name,
			    (uint32_t)(m[i].addr & ~(PAGE - 1)), (uint32_t)m[i].addr, err,
			    mark_name(*(const volatile uint32_t *)m[i].addr),
			    err ? "FAIL" : "PASS");
	}
	shell_print(sh, "Next: 'spike reboot' (later also 'spike off' + Function). Comes back with "
			"Track1+2 lit and T1 MOD1 => S1 PASS. Sits in the bootloader (lsusb "
			"2367:1701) => it checks the image: S1 FAIL, recover by reflashing.");
	return 0;
}

/* ---------------- T2/T3: RAM survey ---------------- */

/* nRF52840: 256 KB RAM, 0x20000000-0x20040000; the top 256 B is the CONTRACTS §2b handoff
 * block, outside sram0 on board sp1, so it is filled too.
 */
#define RAM_TOP 0x20040000U
#define RAM_PAT 0xA5A5A5A5U /* word at a = a ^ RAM_PAT */
#define HANDOFF 0x2003FF00U

/* Everything Zephyr uses (data, bss, noinit: every thread stack, the ISR stack, the
 * kernel heap) ends at _image_ram_end. The libc malloc arena would take the rest of sram0
 * and write heap headers into it at boot, so it is off (prj.conf, asserted here).
 */
BUILD_ASSERT(!IS_ENABLED(CONFIG_COMMON_LIBC_MALLOC) || CONFIG_COMMON_LIBC_MALLOC_ARENA_SIZE == 0);
static uintptr_t fill_start(void)
{
	return ROUND_UP((uintptr_t)_image_ram_end, 4);
}

static int cmd_ramfill(const struct shell *sh, size_t argc, char **argv)
{
	uintptr_t s = fill_start();

	if ((uintptr_t)&s >= s) { /* our stack must be below the fill */
		shell_error(sh, "refusing: stack %p above %08x", (void *)&s, (uint32_t)s);
		return -EFAULT;
	}
	for (volatile uint32_t *p = (uint32_t *)s; (uintptr_t)p < RAM_TOP; p++) {
		*p = (uint32_t)(uintptr_t)p ^ RAM_PAT;
	}
	NRF_POWER->GPREGRET2 = GPR2_FILLED;
	shell_print(sh, "T2 filled %08x-%08x (%u B), GPREGRET2=%02x. Now ONE of: spike reboot | "
			"spike wdtreset | spike off; then spike ramcheck",
		    (uint32_t)s, RAM_TOP, (uint32_t)(RAM_TOP - s), GPR2_FILLED);
	return 0;
}

static void ram_print(const struct shell *sh)
{
	static const char *const what[] = {"filled, no spike reset cmd (USB/power event?)",
					   "stamped before soft reset (SREQ)",
					   "stamped before WDT reset", "stamped before SYSTEM_OFF"};
	uint32_t g2 = T0(R_GPREGRET2);

	shell_print(sh, "T3 GPREGRET2 at entry=%02x: %s", g2,
		    g2 >= GPR2_FILLED && g2 <= GPR2_OFF
			    ? what[g2 - GPR2_FILLED]
			    : "not a spike code: lost, or no ramfill before this reset");

	/* Coalesced runs of intact (+) / changed (-) words. */
	char line[160];
	int n = 0, runs = 0;
	uint32_t ok = 0, total = 0, h_ok = 0;
	uintptr_t run = fill_start();
	bool cur = false;

	for (uintptr_t a = fill_start(); a <= RAM_TOP; a += 4) {
		bool good = a < RAM_TOP && *(const volatile uint32_t *)a == (a ^ RAM_PAT);

		if (a < RAM_TOP) {
			total++;
			ok += good;
			h_ok += good && a >= HANDOFF;
		}
		if (a == fill_start()) {
			cur = good;
		} else if (a == RAM_TOP || good != cur) {
			if (runs < 12) {
				n += snprintk(line + n, sizeof(line) - n, " %c%05x-%05x",
					      cur ? '+' : '-', (uint32_t)(run & 0xFFFFF),
					      (uint32_t)(a & 0xFFFFF));
				if (n > 120) {
					shell_print(sh, "T2 map%s", line);
					n = 0;
				}
			}
			runs++;
			run = a;
			cur = good;
		}
	}
	if (n) {
		shell_print(sh, "T2 map%s", line);
	}
	shell_print(sh, "T2 intact %u/%u words (%u%%), %d runs%s | handoff 2003ff00-20040000 %u/64 "
			"intact | +=intact -=changed, offsets from 0x20000000",
		    ok, total, total ? ok * 100 / total : 0, runs, runs > 12 ? " (first 12 shown)" : "",
		    h_ok);
}

static int cmd_ramcheck(const struct shell *sh, size_t argc, char **argv)
{
	print_rr(sh, "T2 this boot: ", T0(R_RESETREAS));
	ram_print(sh);
	return 0;
}

/* ---------------- resets ---------------- */

static void stamp(uint8_t code)
{
	NRF_POWER->GPREGRET2 = code;
	NRF_POWER->RESETREAS = 0xFFFFFFFF; /* so the next boot shows only this reset */
}

static int cmd_reboot(const struct shell *sh, size_t argc, char **argv)
{
	stamp(GPR2_SREQ);
	shell_print(sh, "GPREGRET2=%02x, soft reset (SREQ)...", GPR2_SREQ);
	k_msleep(200);
	sys_reboot(SYS_REBOOT_COLD);
	return 0;
}

static int cmd_wdtreset(const struct shell *sh, size_t argc, char **argv)
{
	if (!nrf_wdt_started_check(NRF_WDT)) {
		shell_error(sh, "WDT not running (bootloader didn't start it): log that; no test");
		return -ENOTSUP;
	}
	stamp(GPR2_WDT);
	k_timer_stop(&wdt_timer);
	/* The kit stops feeding once channel 0 is ~4 s late, then the WDT runs out. */
	shell_print(sh, "GPREGRET2=%02x, feeding stopped: WDT reset in <= 4000 + %u ms", GPR2_WDT,
		    (uint32_t)((uint64_t)NRF_WDT->CRV * 1000 / 32768));
	k_msleep(100);
	for (;;) {
		k_busy_wait(1000); /* stay awake: WDT.CONFIG may pause it in sleep */
	}
	return 0;
}

static int cmd_off(const struct shell *sh, size_t argc, char **argv)
{
	shell_print(sh, "GPREGRET2=%02x, SYSTEM_OFF. Wake: unplug + replug USB (VBUS) or press "
			"Function.", GPR2_OFF);
	k_msleep(200);
	stamp(GPR2_OFF);
	sprl_poweroff(); /* parks outputs, waits for Function release, clears RESETREAS */
	return 0;
}

/* ---------------- T4: page 0xFF000 (read only) ---------------- */

/* ACL region with read disabled [MDK ACL_ACL_PERM_READ_Msk] would fault on read. */
static bool acl_no_read(uintptr_t a)
{
	for (int i = 0; i < ACL_REGIONS_COUNT; i++) {
		uint32_t base = NRF_ACL->ACL[i].ADDR, size = NRF_ACL->ACL[i].SIZE;

		if (size && a >= base && a < base + size &&
		    (NRF_ACL->ACL[i].PERM & ACL_ACL_PERM_READ_Msk)) {
			return true;
		}
	}
	return false;
}

static void hex(char *out, const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		snprintk(out + 2 * i, 3, "%02x", p[i]);
	}
}

static void page_summary(const struct shell *sh, uintptr_t a, bool full)
{
	const uint8_t *p = (const uint8_t *)a;
	char h[129];
	uint32_t nff = 0;

	if (acl_no_read(a)) {
		shell_print(sh, "T4 %05x: ACL read-protected, not read", (uint32_t)a);
		return;
	}
	for (uint32_t i = 0; i < PAGE; i++) {
		nff += p[i] != 0xFF;
	}
	shell_print(sh, "T4 %05x crc32=%08x non-FF=%u", (uint32_t)a, crc32_ieee(p, PAGE), nff);
	hex(h, p, 64);
	shell_print(sh, "T4 %05x first64 %s", (uint32_t)a, h);
	hex(h, p + PAGE - 64, 64);
	shell_print(sh, "T4 %05x last64  %s", (uint32_t)a, h);
	for (uint32_t i = 0; full && i < PAGE; i += 32) {
		for (int j = 0; j < 32; j++) {
			if (p[i + j] != 0xFF) {
				hex(h, p + i, 32);
				shell_print(sh, "%05x: %s", (uint32_t)(a + i), h);
				break;
			}
		}
	}
}

static int cmd_ff000(const struct shell *sh, size_t argc, char **argv)
{
	bool full = argc > 1 && !strcmp(argv[1], "full");

	page_summary(sh, 0xFF000, full); /* bootloader settings? read only */
	page_summary(sh, 0xFE000, false); /* bootloader-adjacent, not ours: watch for foreign writes */
	/* Launcher lstate page. The standalone spike (> 60 KB at 0x20000) covers it with its
	 * own code, so this only means something if the spike ever runs at 0x30000.
	 */
	page_summary(sh, 0x2F000, false);
	return 0;
}

/* ---------------- T5: UICR / APPROTECT (read only) ---------------- */

static int cmd_uicr(const struct shell *sh, size_t argc, char **argv)
{
	uint32_t nfc = NRF_UICR->NFCPINS, ap = NRF_UICR->APPROTECT, var = NRF_FICR->INFO.VARIANT;
	uint32_t pall = ap & UICR_APPROTECT_PALL_Msk;

	/* NFCPINS bit 0 PROTECT: 1 = NFC antenna, 0 = GPIO [MDK UICR_NFCPINS_PROTECT_*].
	 * P0.09 = TAS2505 reset, P0.10 = BT reset: sprl_poweroff() drives both as GPIO.
	 */
	shell_print(sh, "T5 UICR.NFCPINS=%08x -> P0.09/P0.10 are %s", nfc,
		    (nfc & UICR_NFCPINS_PROTECT_Msk) ? "NFC pins (GPIO drive ignored!)" : "GPIO");
	/* PALL [MDK UICR_APPROTECT_PALL_*]: 0x00 Enabled, 0x5A HwDisabled; 0xFF (erased) means
	 * unprotected on build codes before F (rev 1/2), protected on F+ (rev 3) unless the
	 * firmware also writes APPROTECT.DISABLE [nRF52840 PS v1.7+, "APPROTECT"].
	 */
	shell_print(sh, "T5 UICR.APPROTECT=%08x PALL=%02x (%s) | FICR PART=%x VARIANT=%c%c%c%c", ap,
		    pall,
		    pall == UICR_APPROTECT_PALL_Enabled	 ? "Enabled: SWD locked"
		    : pall == UICR_APPROTECT_PALL_HwDisabled ? "HwDisabled"
							     : "erased: see build code",
		    NRF_FICR->INFO.PART, (char)(var >> 24), (char)(var >> 16), (char)(var >> 8),
		    (char)var);
	for (int i = 0; i < ACL_REGIONS_COUNT; i++) {
		if (NRF_ACL->ACL[i].SIZE) {
			shell_print(sh, "T5 ACL%d addr=%08x size=%08x perm=%x (bit1 no-write, bit2 "
					"no-read)",
				    i, NRF_ACL->ACL[i].ADDR, NRF_ACL->ACL[i].SIZE,
				    NRF_ACL->ACL[i].PERM);
		}
	}
	return 0;
}

/* ---------------- T6 print ---------------- */

static int settle_ms(const int16_t *v)
{
	int last = -1;

	for (int i = 0; i < T6_MS; i++) {
		if (abs(v[i] - v[T6_MS - 1]) > T6_TOL) {
			last = i;
		}
	}
	return last + 1;
}

static void t6_line(const struct shell *sh, const char *name, const int16_t *v)
{
	static const int at[] = {0, 1, 2, 3, 5, 10, 20, 50, 100, 150, 200, 300, T6_MS - 1};
	char s[100];
	int n = 0;

	for (size_t i = 0; i < ARRAY_SIZE(at); i++) {
		n += snprintk(s + n, sizeof(s) - n, " %d", v[at[i]]);
	}
	/* gain 1/4, ref VDD/4 -> full scale = VDD; ~mV assumes 3.3 V (sp1 dts vref-mv 825 x 4) */
	shell_print(sh, "T6 %-6s final=%d (~%dmV) settled=%dms | @0,1,2,3,5,10,20,50,100,150,200,300,"
			"499ms:%s",
		    name, v[T6_MS - 1], v[T6_MS - 1] * 3300 / 4096, settle_ms(v), s);
}

static int cmd_boottiming(const struct shell *sh, size_t argc, char **argv)
{
	int fn_last = 0;

	for (int i = 1; i < T6_MS; i++) {
		if (t6_fn[i] != t6_fn[i - 1]) {
			fn_last = i;
		}
	}
	shell_print(sh, "T6 boot: t=0 at EARLY init (<1 ms after reset); P1.10 driven high at t=0 "
			"(T0 shows how the bootloader left it); 1 sample/~1 ms; settled = last "
			"sample >%d raw off the final value",
		    T6_TOL);
	t6_line(sh, "tracks", t6_tr);
	t6_line(sh, "vol", t6_vo);
	shell_print(sh, "T6 fn P0.27 (0=pressed) first=%u final=%u last-change=%dms", t6_fn[0],
		    t6_fn[T6_MS - 1], fn_last);
	return 0;
}

/* ---------------- T7: eMMC (read only) ---------------- */

#define EMMC_SEC_COUNT 7733248U /* chattock maintenance425 main.c:134-140 */

static int cmd_emmc(const struct shell *sh, size_t argc, char **argv)
{
	static uint8_t blk[SPRL_EMMC_BLOCK];
	uint32_t blocks = 0;
	int err = sprl_emmc_init(&blocks);

	shell_print(sh, "T7 init=%d SEC_COUNT=%u (%u MiB)%s", err, blocks, blocks / 2048,
		    err ? "" : blocks == EMMC_SEC_COUNT ? " = expected 7733248" : " != 7733248!");
	if (!err) {
		err = sprl_emmc_read(0, blk, 1);
		if (err) {
			shell_print(sh, "T7 block0 read err=%d", err);
		} else {
			char h[65], a[33];

			hex(h, blk, 32);
			for (int i = 0; i < 32; i++) {
				a[i] = blk[i] >= 0x20 && blk[i] < 0x7F ? blk[i] : '.';
			}
			a[32] = 0;
			/* stock album magic [ref assets wiki/Album-metadata-format.md:5] */
			shell_print(sh, "T7 block0 crc32=%08x %s", crc32_ieee(blk, sizeof(blk)),
				    memcmp(blk, "ALBUM_PRESENT", 13) ? "no ALBUM_PRESENT"
								     : "ALBUM_PRESENT (stock album)");
			shell_print(sh, "T7 block0[0..32] %s |%s|", h, a);
		}
	}
	sprl_emmc_off();
	return 0;
}

/* ---------------- adc, all ---------------- */

static const struct adc_dt_spec ladder_tracks =
	ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), tracks);
static const struct adc_dt_spec ladder_vol = ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), volume);

static int adc_mv(const struct adc_dt_spec *ch)
{
	int16_t raw = 0;
	struct adc_sequence seq = {.buffer = &raw, .buffer_size = sizeof(raw)};
	int32_t mv;

	if (adc_channel_setup_dt(ch) || adc_sequence_init_dt(ch, &seq) || adc_read_dt(ch, &seq)) {
		return -1;
	}
	mv = raw;
	adc_raw_to_millivolts_dt(ch, &mv);
	return mv;
}

static int cmd_adc(const struct shell *sh, size_t argc, char **argv)
{
	for (int i = 0; i < 50; i++) {
		shell_print(sh, "P0.27=%u tracks=%4dmV vol=%4dmV", nrf_gpio_pin_read(FN_PIN),
			    adc_mv(&ladder_tracks), adc_mv(&ladder_vol));
		k_msleep(200);
	}
	return 0;
}

/* ---------------- unplug wake (SYSTEM_OFF wakes when USB is pulled) ---------------- */

/* Every pin with SENSE set: any of them wakes SYSTEM_OFF [MDK GPIO PIN_CNF.SENSE]. */
static void sense_audit(const struct shell *sh)
{
	static const char *const lvl[] = {"", "?", "high", "low"};
	int n = 0;

	for (int port = 0; port < 2; port++) {
		NRF_GPIO_Type *g = port ? NRF_P1 : NRF_P0;

		for (int i = 0; i < (port ? 16 : 32); i++) {
			uint32_t sense = (g->PIN_CNF[i] >> GPIO_PIN_CNF_SENSE_Pos) & 3;

			if (sense) {
				shell_print(sh, "sense P%d.%02d=%s now=%u", port, i, lvl[sense],
					    (unsigned)((g->IN >> i) & 1));
				n++;
			}
		}
	}
	shell_print(sh, "sense: %d pin(s) can wake SYSTEM_OFF (+ USB plug-in)", n);
}

/* Function (P0.27) and VBUS, every 20 ms from boot; changes only. Survives an unplug (no reset). */
#define PINLOG_N 64
static struct { uint32_t ms; uint8_t fn, vbus; } pinlog[PINLOG_N];
static atomic_t pinlog_len;

static void pinlog_main(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	uint8_t fn = 2, vbus = 2;

	for (;;) {
		uint8_t f = nrf_gpio_pin_read(FN_PIN);
		uint8_t v = !!(NRF_POWER->USBREGSTATUS & POWER_USBREGSTATUS_VBUSDETECT_Msk);
		int n = atomic_get(&pinlog_len);

		if ((f != fn || v != vbus) && n < PINLOG_N) {
			pinlog[n].ms = k_uptime_get_32();
			pinlog[n].fn = f;
			pinlog[n].vbus = v;
			atomic_set(&pinlog_len, n + 1);
		}
		fn = f;
		vbus = v;
		k_msleep(20);
	}
}
K_THREAD_DEFINE(pinlog_tid, 512, pinlog_main, NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);

static int cmd_pinlog(const struct shell *sh, size_t argc, char **argv)
{
	int n = atomic_get(&pinlog_len);

	shell_print(sh, "pinlog: Function P0.27 (0=pressed) and VBUS, every change since boot (%d%s)", n,
		    n == PINLOG_N ? ", full" : "");
	for (int i = 0; i < n; i++) {
		shell_print(sh, "pinlog %7u ms fn=%u vbus=%u", pinlog[i].ms, pinlog[i].fn, pinlog[i].vbus);
	}
	shell_print(sh, "now: fn=%u vbus=%u", nrf_gpio_pin_read(FN_PIN),
		    !!(NRF_POWER->USBREGSTATUS & POWER_USBREGSTATUS_VBUSDETECT_Msk));
	sense_audit(sh);
	return 0;
}

extern struct z_sprl_poweroff_opts { bool drop_btn_rail; bool no_fn_wake; } z_sprl_poweroff_opts;

/* spike offx <drop|keep> <fn|usb>: button rail P1.10 low (the old sequence) or left high (normal); wake on
 * Function + USB (normal) or USB plug-in only. */
static int cmd_offx(const struct shell *sh, size_t argc, char **argv)
{
	bool keep = !strcmp(argv[1], "keep"), usb = !strcmp(argv[2], "usb");

	if ((!keep && strcmp(argv[1], "drop")) || (!usb && strcmp(argv[2], "fn"))) {
		shell_error(sh, "usage: spike offx <drop|keep> <fn|usb>");
		return -EINVAL;
	}
	z_sprl_poweroff_opts.drop_btn_rail = !keep;
	z_sprl_poweroff_opts.no_fn_wake = usb;
	sense_audit(sh);
	shell_print(sh, "GPREGRET2=%02x, SYSTEM_OFF, button rail %s, wake: %s.", GPR2_OFF,
		    keep ? "kept high" : "off", usb ? "USB plug-in only" : "Function or USB plug-in");
	k_msleep(200);
	stamp(GPR2_OFF);
	sprl_poweroff();
	return 0;
}

static int cmd_all(const struct shell *sh, size_t argc, char **argv)
{
	shell_print(sh, "== sp-1ral spike all ==");
	cmd_t0(sh, 0, NULL);
	t1_print(sh);
	cmd_ramcheck(sh, 0, NULL);
	cmd_ff000(sh, 0, NULL);
	cmd_uicr(sh, 0, NULL);
	cmd_boottiming(sh, 0, NULL);
	cmd_emmc(sh, 0, NULL);
	shell_print(sh, "== end ==");
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(spike_cmds,
	SHELL_CMD(all, NULL, "every read-only probe (paste into your log)", cmd_all),
	SHELL_CMD(report, NULL, "= all", cmd_all),
	SHELL_CMD(t0, NULL, "T0/T8: reset-vector registers", cmd_t0),
	SHELL_CMD(selfwrite, NULL, "T1: marker into 3 own-image pages (writes own flash)",
		  cmd_selfwrite),
	SHELL_CMD(ramfill, NULL, "T2: pattern into free RAM", cmd_ramfill),
	SHELL_CMD(ramcheck, NULL, "T2/T3: what survived the last reset", cmd_ramcheck),
	SHELL_CMD(reboot, NULL, "soft reset (stamps GPREGRET2)", cmd_reboot),
	SHELL_CMD(wdtreset, NULL, "stop feeding -> WDT reset (stamps GPREGRET2)", cmd_wdtreset),
	SHELL_CMD(off, NULL, "SYSTEM_OFF (stamps GPREGRET2)", cmd_off),
	SHELL_CMD_ARG(ff000, NULL, "T4: page 0xFF000/0xFE000/0x2F000 summary [full]", cmd_ff000,
		      1, 1),
	SHELL_CMD(uicr, NULL, "T5: NFCPINS, APPROTECT, ACL", cmd_uicr),
	SHELL_CMD(boottiming, NULL, "T6: ladder settle times at boot", cmd_boottiming),
	SHELL_CMD(emmc, NULL, "T7: eMMC init + block 0 (read only)", cmd_emmc),
	SHELL_CMD(adc, NULL, "live ladders 10 s", cmd_adc),
	SHELL_CMD(pinlog, NULL, "Function + VBUS changes since boot, and the wake pins", cmd_pinlog),
	SHELL_CMD_ARG(offx, NULL, "SYSTEM_OFF variant: <drop|keep> button rail, wake <fn|usb>",
		      cmd_offx, 3, 0),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(spike, &spike_cmds, "sp-1ral hardware spike", NULL);

int main(void)
{
	k_timer_start(&wdt_timer, K_NO_WAIT, K_MSEC(1000));

	/* Play 1 blinks = spike running. Track 1 lit; Track 1+2 = a T1 marker is MOD1. */
	const struct device *leds = DEVICE_DT_GET(DT_PATH(leds));

	led_on(leds, 4);
	if (any_mod()) {
		led_on(leds, 5);
	}
	for (bool on = true;; on = !on) {
		on ? led_on(leds, 0) : led_off(leds, 0);
		k_msleep(500);
	}
}
