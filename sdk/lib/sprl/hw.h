/*
 * sp-1ral SDK private hardware layer. hw_nrf.c = the SP-1 (nRF52840 registers),
 * sim/hw_sim.c = native_sim (CONTRACTS.md §7). Not an app API.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SPRL_HW_H_
#define SPRL_HW_H_
#include <stdbool.h>
#include <stdint.h>
#include <zephyr/toolchain.h>
#include <sprl/handoff.h>

/* z_sprl_hw_reboot() reasons = the sim's exit codes (CONTRACTS.md §7). */
#define Z_SPRL_HW_EXIT     10
#define Z_SPRL_HW_POWEROFF 11
#define Z_SPRL_HW_WDT      12
#define Z_SPRL_HW_FAULT    13

/* RESETREAS at boot; clears the bits it returns. */
uint32_t z_sprl_hw_resetreas_take(void);
/* Unplug-caused VBUS wake (no USB power): straight back to SYSTEM_OFF. Else returns. */
void z_sprl_hw_false_usb_wake(void);
void z_sprl_hw_wdt_feed(void);
/* Function (P0.27) pressed, read raw; ISR-safe. False unless the pin can be trusted. */
bool z_sprl_hw_fn_down(void);
uint8_t z_sprl_hw_gpregret2_get(void);
void z_sprl_hw_gpregret2_set(uint8_t val);
volatile struct sprl_handoff *z_sprl_hw_handoff(void);
/* Clear RESETREAS and reboot (sim: exit with code `why`). */
FUNC_NORETURN void z_sprl_hw_reboot(int why);
/* Clear RESETREAS and enter SYSTEM_OFF (sim: exit 11). */
FUNC_NORETURN void z_sprl_hw_poweroff(void);

#endif /* SPRL_HW_H_ */
