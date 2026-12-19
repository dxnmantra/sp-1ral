/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include <zephyr/sys/crc.h>
#include <sprl/sprl.h>
#include "hw.h"

uint32_t sprl_handoff_crc(const struct sprl_handoff *h)
{
	return crc32_ieee((const uint8_t *)h, offsetof(struct sprl_handoff, crc32));
}

bool sprl_handoff_valid(const struct sprl_handoff *h)
{
	return h->magic == SPRL_HANDOFF_MAGIC && h->abi == SPRL_ABI &&
	       h->size == sizeof(*h) && h->crc32 == sprl_handoff_crc(h);
}

bool sprl_handoff_read(struct sprl_handoff *out)
{
	memcpy(out, (const void *)z_sprl_hw_handoff(), sizeof(*out));
	if (sprl_handoff_valid(out)) {
		return true;
	}
	memset(out, 0, sizeof(*out));
	out->image_slot = SPRL_SLOT_UNKNOWN;
	return false;
}

void sprl_handoff_write(struct sprl_handoff *in)
{
	in->magic = SPRL_HANDOFF_MAGIC;
	in->abi = SPRL_ABI;
	in->size = sizeof(*in);
	in->crc32 = sprl_handoff_crc(in);
	memcpy((void *)z_sprl_hw_handoff(), in, sizeof(*in));
}

#ifdef CONFIG_SPRL_SAFETY
void z_sprl_run_hook(void (*hook)(void)); /* safety.c: bounded WDT window */
#else
__weak void sprl_on_exit(void)
{
}
#define z_sprl_run_hook(hook) hook()
#define z_sprl_end_thread(what)
#endif

static FUNC_NORETURN void leave(uint32_t request, uint32_t arg, uint8_t gpregret2)
{
	struct sprl_handoff h;

	z_sprl_run_hook(sprl_on_exit);

	(void)sprl_handoff_read(&h);
	h.request = request;
	h.request_arg = arg;
	sprl_handoff_write(&h);
	/* GPREGRET2 is the primary channel (the RAM block is best effort). */
	sprl_gpregret2_set(gpregret2);
	z_sprl_hw_reboot(Z_SPRL_HW_EXIT);
}

FUNC_NORETURN void sprl_exit(void)
{
	z_sprl_end_thread(Z_SPRL_END_EXIT); /* safety.c: returns only on the kit's end thread */
	leave(SPRL_REQ_OPEN_MENU, 0, SPRL_GPREGRET2_OPEN_MENU);
}

FUNC_NORETURN void sprl_boot_slot(uint32_t slot)
{
	if (slot >= SPRL_BOOT_SLOTS) {
		sprl_exit();
	}
	z_sprl_end_thread(Z_SPRL_END_BOOT | (int)slot);
	leave(SPRL_REQ_BOOT_SLOT, slot, sprl_gpregret2_boot_slot(slot));
}

FUNC_NORETURN void sprl_restart(void)
{
	z_sprl_end_thread(Z_SPRL_END_RESTART);
	z_sprl_run_hook(sprl_on_exit);

	/* No request: GPREGRET2 0 and an invalid RAM block = the launcher boots the app slot. */
	memset((void *)z_sprl_hw_handoff(), 0, sizeof(struct sprl_handoff));
	sprl_gpregret2_set(SPRL_GPREGRET2_NONE);
	z_sprl_hw_reboot(Z_SPRL_HW_EXIT);
}

uint8_t sprl_gpregret2_get(void)
{
	return z_sprl_hw_gpregret2_get();
}

void sprl_gpregret2_set(uint8_t val)
{
	z_sprl_hw_gpregret2_set(val);
}
