/*
 * Launcher fast path: jump to the app before Zephyr initializes anything.
 *
 * Runs as soc_early_reset_hook (CONFIG_SOC_EARLY_RESET_HOOK, selected in
 * launcher/Kconfig). zephyr/arch/arm/core/cortex_m/reset.S calls it first thing in
 * z_arm_reset: no RAM init, no SystemInit, no clocks, no drivers. Registers only, no
 * stack, no RAM. Returning (bx lr) = normal Zephyr boot into the launcher's main().
 *
 * Why here and not in a PRE_KERNEL_1 SYS_INIT: by PRE_KERNEL_1 Zephyr has already run
 * SystemInit (errata writes), soc_early_init_hook, the NVIC priority setup and the
 * data/bss init. Jumping from this hook gives the app the peripheral state the TE
 * bootloader left (LFCLK/HFCLK, PWM2/3, SAADC started [TKT wiki Bootloader.md:5]), as
 * DESIGN "Boot flow" step 2 asks.
 *
 * Reference pattern: chattock Tape Looper 4.0 dispatch.S, which routes on GPREGRET2 at
 * the reset vector and does VTOR = base; MSP = [base]; bx [base+4] into Zephyr images,
 * in production [docs/research/2026-12-14-prior-evidence.md S3, S6, citing
 * chattock:tools/startup612/dispatch.S:25-30,71-80,94-103].
 *
 * The decision (lstate sha, combo, requests) is made by the launcher's main() on the
 * previous boot. It arms this path with GPREGRET2 = SPRL_GPREGRET2_LAUNCH and a soft
 * reset (D-006: GPREGRET2 survives the TE bootloader, RAM does not). Verdict: jump and
 * clear GPREGRET2, or write SPRL_GPREGRET2_REFUSED and return to the normal boot.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>

/* nRF52840 POWER registers [hal_nordic mdk nrf52840.h NRF_POWER_Type; base 0x40000000].
 * main.c BUILD_ASSERTs these against the MDK.
 */
#define POWER_RESETREAS  0x40000400
#define POWER_GPREGRET2  0x40000520
#define RESETREAS_SREQ   (1 << 2)
/* Must equal SPRL_GPREGRET2_LAUNCH/_REFUSED, SPRL_APP_ADDR, SPRL_APP_SIZE, SPRL_HANDOFF_ADDR
 * (sdk/include/sprl/abi.h); main.c BUILD_ASSERTs this.
 */
#define LAUNCH_CODE      0x5B
#define REFUSED_CODE     0x5C
#define APP_ADDR         0x30000
#define APP_SIZE         0xCD000
#define RAM_START        0x20000000
#define SP_MAX           0x2003FF00
/* ARMv7-M System Control Space [ARMv7-M ARM B3.2.2, B3.3.2, B3.4.3] */
#define NVIC_ICER0       0xE000E180
#define NVIC_ICPR0       0xE000E280
#define SYST_CSR         0xE000E010
#define SCB_ICSR         0xE000ED04
#define ICSR_PENDSV_ST_CLR ((1 << 27) | (1 << 25))
#define SCB_VTOR         0xE000ED08

_ASM_FILE_PROLOGUE

GTEXT(soc_early_reset_hook)
SECTION_FUNC(TEXT, soc_early_reset_hook)
	/* Armed by the launcher's previous boot? Anything else (other firmwares' codes,
	 * requests for main) is left alone. GPREGRET (0x4000051C) is never touched (D-003).
	 * r0 = &GPREGRET2 until the verdict.
	 */
	ldr	r0, =POWER_GPREGRET2
	ldr	r1, [r0]
	cmp	r1, #LAUNCH_CODE
	bne	.Lnormal

	/* Only after a soft reset (D-006). */
	ldr	r3, =POWER_RESETREAS
	ldr	r1, [r3]
	tst	r1, #RESETREAS_SREQ
	beq	.Lrefused

	/* Vector check (CONTRACTS §3). main() checked lstate + app tag (full-image crc,
	 * D-025) + vectors one reset ago; this guards against anything that changed in
	 * between.
	 * r1 = initial SP, r2 = reset handler.
	 */
	ldr	r3, =APP_ADDR
	ldr	r1, [r3]
	ldr	r2, [r3, #4]
	/* SP in (RAM_START, SP_MAX]: (sp - RAM_START - 1) <= SP_MAX - RAM_START - 1 */
	ldr	r3, =(RAM_START + 1)
	subs	r3, r1, r3
	ldr	r12, =(SP_MAX - RAM_START - 1)
	cmp	r3, r12
	bhi	.Lrefused
	/* Reset handler: Thumb bit set ... */
	tst	r2, #1
	beq	.Lrefused
	/* ... and inside the app slot: (pc - APP_ADDR - 1) < APP_SIZE */
	ldr	r3, =(APP_ADDR + 1)
	subs	r3, r2, r3
	ldr	r12, =APP_SIZE
	cmp	r3, r12
	bhs	.Lrefused

	/* Jumping: consume LAUNCH (one-shot, so a bad image can't make a jump loop). */
	movs	r3, #0
	str	r3, [r0]

	/* 1. Mask interrupts while the vector table and stack change under us. */
	cpsid	i

	/* 2. Disable and un-pend every NVIC interrupt the TE bootloader may have left
	 *    enabled. Otherwise one could fire into the app before its driver connected a
	 *    handler (Zephyr: spurious IRQ -> fatal -> reboot loop). 8 words covers every
	 *    ARMv7-M; the nRF52840 uses 2.
	 */
	ldr	r3, =NVIC_ICER0
	ldr	r12, =NVIC_ICPR0
	mvn	r0, #0
	.rept	8
	str	r0, [r3], #4
	str	r0, [r12], #4
	.endr

	/* 3. Stop SysTick and clear pending SysTick/PendSV: they are core exceptions, not
	 *    NVIC IRQs, so step 2 doesn't cover them.
	 */
	ldr	r3, =SYST_CSR
	movs	r0, #0
	str	r0, [r3]
	ldr	r3, =SCB_ICSR
	ldr	r0, =ICSR_PENDSV_ST_CLR
	str	r0, [r3]

	/* 4. Thread mode on MSP, privileged (CONTROL = 0), in case the bootloader left
	 *    PSP selected. Then VTOR = app base so the app's exceptions use its table.
	 */
	movs	r0, #0
	msr	CONTROL, r0
	isb
	ldr	r0, =APP_ADDR
	ldr	r3, =SCB_VTOR
	str	r0, [r3]
	dsb
	isb

	/* 5. MSP = vector[0], like a hardware reset would load it. */
	msr	MSP, r1

	/* 6. Unmask (PRIMASK = 0, the reset value) and branch to vector[1]. Nothing can
	 *    fire: every NVIC line is disabled and SysTick is off.
	 */
	cpsie	i
	bx	r2

	/* Refused: say so instead of clearing (review FW-07). main() reads REFUSED and
	 * opens the menu rather than relaunching into the same refusal.
	 */
.Lrefused:
	movs	r1, #REFUSED_CODE
	str	r1, [r0]
.Lnormal:
	bx	lr
