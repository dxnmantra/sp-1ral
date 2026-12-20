/*
 * sp-1ral SDK: run-time API for apps.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SPRL_SPRL_H_
#define SPRL_SPRL_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/toolchain.h>
#include <sprl/abi.h>
#include <sprl/handoff.h>

#ifdef __cplusplus
extern "C" {
#endif

/* RESETREAS as it was at boot, before the safety kit cleared it. */
uint32_t sprl_reset_reason(void);

/* Watchdog (CONFIG_SPRL_SAFETY). The TE bootloader starts a ~5 s WDT; the kit never
 * starts one. Only the kit's 500 ms timer ISR feeds it, and only while all of these hold:
 *  - the kit's heartbeat went round the system workqueue and the input path within 2 s
 *    (proves the key drivers, the 3 s power-off and the Track1+4 exit can still run);
 *  - every app channel is within its deadline. A kit gesture in progress (Track1+4 or
 *    vol+ & vol- held or armed, Function held) overrides late channels for at most 10 s;
 *  - Function has not been held CONFIG_SPRL_DEADMAN_MS (8 s by default; dead-man, for good:
 *    WDT reset ~5 s later, launcher safe menu, even with every thread frozen), see
 *    sprl_deadman_defer();
 *  - once exit/power-off has started: only its deadline counts (CONFIG_SPRL_HOOK_MAX_MS).
 * A blocked system workqueue or a spinning cooperative thread therefore resets in ~7 s.
 */

/* Channel 0. With CONFIG_SPRL_WDT_APP_FEED=y (formerly SPRL_WDT_TIMER_FEED=n) the app
 * must call this at least every ~4 s from boot; else it does nothing. ISR-safe.
 */
void sprl_wdt_feed(void);

/* Another liveness channel: sprl_wdt_channel_feed(id) at least every deadline_ms, from
 * the thread it watches, or the device resets. 3 channels; returns the id, -ENOMEM when
 * none is left, -EINVAL for 0 ms. A channel can't be removed.
 */
int sprl_wdt_channel_add(const char *name, uint32_t deadline_ms);
void sprl_wdt_channel_feed(int id);

/* Function as a held layer (needs CONFIG_SPRL_RESTART_KEY; without it this does nothing):
 * restart the dead-man's CONFIG_SPRL_DEADMAN_MS count. Call it from the thread that reads
 * the keys, once for each key-down edge of another key (Track, Play, rocker, vol) seen
 * while Function is down. Never for a fader, a timer or a key that is merely still held: a
 * hung app must stop deferring, so that Function held with nothing else pressed still
 * resets it. Does nothing while Function is up and from an ISR. The kit takes at most one
 * restart per 500 ms tick, and one continuous Function hold resets the device after
 * CONFIG_SPRL_DEADMAN_MAX_MS (120 s by default) however often it was deferred. An app that
 * never calls this keeps the plain dead-man.
 */
void sprl_deadman_defer(void);

/* pwm_set_pulse_dt() under the kit's LED lock, so app LED writes don't race the kit's
 * exit ack and power-off. Threads only (-EWOULDBLOCK in an ISR: the PWM driver waits for
 * its own interrupt). -EBUSY (LED untouched) while the kit draws: exit ack, restart blink,
 * power-off.
 */
struct pwm_dt_spec;
int sprl_led_set(const struct pwm_dt_spec *led, uint32_t pulse_ns);

/* Back to the launcher menu: GPREGRET2 = 0x5A, RAM block request = OPEN_MENU, clear RESETREAS,
 * cold reboot (CONTRACTS §2). Standalone builds just reboot into themselves.
 * With CONFIG_SPRL_SAFETY the work (hook included) runs on the kit's end thread and the
 * calling thread is parked for good: call it from a thread, never from an ISR. If you call
 * it from a system-workqueue item, that queue stays parked while your hook runs.
 */
FUNC_NORETURN void sprl_exit(void);

/* Restart this app: as sprl_exit() (hook, end deadline, same caller rules), but GPREGRET2 =
 * 0x00 and the RAM block cleared, so the launcher boots the app slot again (CONTRACTS §2c
 * step 6). The kit calls it on vol+ & vol- held CONFIG_SPRL_RESTART_HOLD_MS
 * (CONFIG_SPRL_RESTART_KEY); apps may call it too.
 */
FUNC_NORETURN void sprl_restart(void);

/* Back to the launcher, which installs library slot `slot` and runs it: as sprl_exit() (hook,
 * end deadline, same caller rules), but GPREGRET2 = the slot's BOOT_SLOT code and the RAM
 * block request = BOOT_SLOT (CONTRACTS §2a). Slot 0 is the installer. A slot >= 64 is
 * sprl_exit(). CONFIG_SPRL_CONSOLE_BOOT calls it on the console boot line (§2d).
 */
FUNC_NORETURN void sprl_boot_slot(uint32_t slot);

/* Gate the Track1+Track4 exit gesture (CONFIG_SPRL_EXIT_GESTURE), e.g. off while an app
 * plays, so a long 1+4 hold is music, not an exit. Off: the hold never arms; a pending hold
 * or a lit acknowledgment is canceled. On while 1+4 are held: the hold starts now. Enabled
 * at every boot (RAM state). Gates only that gesture: the restart gesture, the dead-man,
 * the power key and sprl_exit() itself are untouched, and no call turns them off. An app
 * that gates the exit must document its way back (sdk/README.md). Any thread or ISR.
 */
void sprl_exit_enable(bool on);

/* Clean power-down (codecs, BT, LEDs, eMMC, button rail, osc) then SYSTEM_OFF.
 * Waits for the Function button to be released first; wakes on Function or USB.
 * Runs on the kit's end thread, like sprl_exit() (same rules for the caller).
 */
FUNC_NORETURN void sprl_poweroff(void);

/* Optional app hooks (weak, default empty). The kit calls them right before
 * sprl_exit() reboots / sprl_poweroff() shuts down, e.g. to send MIDI note-offs.
 *
 * Context (CONFIG_SPRL_SAFETY=y): always the kit's own "end" thread, a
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
 * gestures never park it). Bound: the whole exit/power-off sequence is fed for
 * CONFIG_SPRL_HOOK_MAX_MS + 1 s (+ 5 s Function-release wait on power-off), then the
 * timer stops feeding and a hook that never returns ends in a WDT reset (the launcher
 * then opens its menu). Cooperative: a hook that busy-waits without sleeping
 * keeps every lower-priority thread (system workqueue included) from running.
 * Without CONFIG_SPRL_SAFETY, sprl_exit() calls sprl_on_exit() in the caller's context.
 */
void sprl_on_exit(void);
void sprl_on_poweroff(void);

/* Internal (safety.c/handoff.c): hand exit/poweroff to the end thread. */
#define Z_SPRL_END_EXIT     1
#define Z_SPRL_END_POWEROFF 2
#define Z_SPRL_END_RESTART  3
#define Z_SPRL_END_BOOT     0x100 /* | slot */
void z_sprl_end_thread(int what);

#ifdef __cplusplus
}
#endif

#endif /* SPRL_SPRL_H_ */
