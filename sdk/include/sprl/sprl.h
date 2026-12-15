/*
 * sp-1ral SDK: run-time API for apps.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SPRL_SPRL_H_
#define SPRL_SPRL_H_

#include <stdint.h>
#include <zephyr/toolchain.h>
#include <sprl/abi.h>
#include <sprl/handoff.h>

#ifdef __cplusplus
extern "C" {
#endif

/* RESETREAS as it was at boot, before the safety kit cleared it. */
uint32_t sprl_reset_reason(void);

/* Feed every enabled WDT reload register now. The kit also feeds every 1 s from a timer
 * unless CONFIG_SPRL_WDT_TIMER_FEED=n; then the app must call this from its own
 * thread(s) at least every ~4 s. Does nothing if the WDT isn't running (the kit never
 * starts it; the TE bootloader does, ~5 s).
 */
void sprl_wdt_feed(void);

/* Back to the launcher menu: GPREGRET2 = 0x5A, RAM block request = OPEN_MENU, clear RESETREAS,
 * cold reboot (CONTRACTS §2). Standalone builds just reboot into themselves.
 * With CONFIG_SPRL_SAFETY the work (hook included) runs on the kit's end thread and the
 * calling thread is parked for good: call it from a thread, never from an ISR. If you call
 * it from a system-workqueue item, that queue stays parked while your hook runs.
 */
FUNC_NORETURN void sprl_exit(void);

/* Clean power-down (codecs, BT, LEDs, eMMC, button rail, osc) then SYSTEM_OFF.
 * Waits for the Function button to be released first; wakes on Function or USB.
 * Runs on the kit's end thread, like sprl_exit() (same rules for the caller).
 */
FUNC_NORETURN void sprl_poweroff(void);

/* Optional app hooks (weak, default empty). The kit calls them right before
 * sprl_exit() reboots / sprl_poweroff() shuts down, e.g. to send MIDI note-offs.
 *
 * Context (CONFIG_SPRL_SAFETY=y, R3-01): always the kit's own "end" thread, a
 * cooperative thread just above the system workqueue's priority, with a
 * CONFIG_SPRL_HOOK_STACK_SIZE stack. Never an ISR, never the system workqueue, never
 * the input thread. So a hook may:
 *  - sleep (k_msleep) and block on semaphores/mutexes;
 *  - use drivers that finish their work on the system workqueue (USB device_next class
 *    TX such as usbd_midi_send(), deferred input drivers): they run while the hook sleeps;
 *  - log.
 * It must not: call sprl_exit()/sprl_poweroff() (a nested call skips the hook), use
 * more stack than CONFIG_SPRL_HOOK_STACK_SIZE leaves (keep big buffers static), or
 * depend on the thread that requested the exit (it is parked: e.g. the system
 * workqueue when the app itself called sprl_exit() from a work item; the kit's own
 * gestures never park it). Bound: the WDT is fed for at most CONFIG_SPRL_HOOK_MAX_MS,
 * then the timer stops feeding and a hook that never returns ends in a WDT reset (the
 * launcher then opens its menu). Cooperative: a hook that busy-waits without sleeping
 * keeps every lower-priority thread (system workqueue included) from running.
 * Without CONFIG_SPRL_SAFETY, sprl_exit() calls sprl_on_exit() in the caller's context.
 */
void sprl_on_exit(void);
void sprl_on_poweroff(void);

/* Internal (safety.c/handoff.c): hand exit/poweroff to the end thread. */
#define Z_SPRL_END_EXIT     1
#define Z_SPRL_END_POWEROFF 2
void z_sprl_end_thread(int what);

#ifdef __cplusplus
}
#endif

#endif /* SPRL_SPRL_H_ */
