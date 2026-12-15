/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/reboot.h>
#include <hal/nrf_power.h>
#include <sprl/sprl.h>

/* CONTRACTS §2: nothing may link over the handoff block. */
BUILD_ASSERT(DT_REG_ADDR(DT_CHOSEN(zephyr_sram)) + DT_REG_SIZE(DT_CHOSEN(zephyr_sram)) <=
		     SPRL_HANDOFF_ADDR,
	     "zephyr,sram overlaps the handoff block; shrink sram0 to 0x3FF00");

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
	memcpy(out, (const void *)SPRL_HANDOFF, sizeof(*out));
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
	memcpy((void *)SPRL_HANDOFF, in, sizeof(*in));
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

FUNC_NORETURN void sprl_exit(void)
{
	struct sprl_handoff h;

	z_sprl_end_thread(Z_SPRL_END_EXIT); /* safety.c: returns only on the kit's end thread */
	z_sprl_run_hook(sprl_on_exit);

	(void)sprl_handoff_read(&h);
	h.request = SPRL_REQ_OPEN_MENU;
	h.request_arg = 0;
	sprl_handoff_write(&h);
	/* D-006: GPREGRET2 is the primary channel (the RAM block is best effort). */
	sprl_gpregret2_set(SPRL_GPREGRET2_OPEN_MENU);
	nrf_power_resetreas_clear(NRF_POWER, UINT32_MAX);
	sys_reboot(SYS_REBOOT_COLD);
}

uint8_t sprl_gpregret2_get(void)
{
	return (uint8_t)nrf_power_gpregret_get(NRF_POWER, 1);
}

void sprl_gpregret2_set(uint8_t val)
{
	nrf_power_gpregret_set(NRF_POWER, 1, val); /* index 1 = GPREGRET2 */
}
