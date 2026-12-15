/*
 * T0: copy the registers the TE bootloader handed us, before Zephyr touches anything.
 *
 * soc_early_reset_hook (CONFIG_SOC_EARLY_RESET_HOOK, selected in apps/spike/Kconfig, same
 * mechanism as launcher/src/fastpath.S) is the first call in z_arm_reset
 * [zephyr arch/arm/core/cortex_m/reset.S]: before SystemInit/soc_reset_hook, before MSP is
 * moved to z_main_stack, before data/bss init, before any clock or driver init. main.c
 * BUILD_ASSERTs CONFIG_INIT_ARCH_HW_AT_BOOT=n, so CONTROL is still the bootloader's.
 *
 * No stack (no push, no call), only r0-r3. The register list is main.c's t0_regs[]
 * ({name, addr} pairs, addr 0 ends it; const, so it sits in flash). Every address in it
 * comes from the MDK/CMSIS types, none is typed here.
 *
 * Storage: the 23 words cannot ride in registers through z_prep_c, and the only retained
 * registers are GPREGRET (never written, D-003) and GPREGRET2 (1 byte, used by T2/T3). So
 * the words go to t0_raw, a .noinit variable: Zephyr's RAM init (bss zero, data copy) never
 * covers .noinit, and nRF52840 SRAM needs no init of its own. The magic is written last, so
 * a half-written capture never reads as valid. main.c's EARLY init checks and clears it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>

/* main.c BUILD_ASSERTs these against struct t0_raw. */
#define T0_MAGIC     0x4B4F3054 /* "T0OK" */
#define OFF_MSP      4
#define OFF_CONTROL  8
#define OFF_V        12
#define REG_STRIDE   8          /* sizeof(struct t0_reg) */
#define REG_ADDR     4          /* offsetof(struct t0_reg, addr) */

_ASM_FILE_PROLOGUE

GTEXT(soc_early_reset_hook)
SECTION_FUNC(TEXT, soc_early_reset_hook)
	ldr	r0, =t0_raw
	mrs	r1, msp
	str	r1, [r0, #OFF_MSP]
	mrs	r1, control
	str	r1, [r0, #OFF_CONTROL]
	add	r2, r0, #OFF_V
	ldr	r3, =t0_regs
1:	ldr	r1, [r3, #REG_ADDR]
	cbz	r1, 2f
	ldr	r1, [r1]
	str	r1, [r2], #4
	adds	r3, #REG_STRIDE
	b	1b
2:	ldr	r1, =T0_MAGIC
	str	r1, [r0]
	bx	lr
