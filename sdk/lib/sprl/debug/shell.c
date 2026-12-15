/*
 * Debug kit shell commands (CONFIG_SPRL_DEBUG). Read-only: nothing here writes flash,
 * RAM outside its own stack, GPREGRET/GPREGRET2 or the eMMC, and nothing stops or
 * reschedules a thread.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/version.h>
#include <sprl/sprl.h>
#ifdef CONFIG_SPRL_EMMC
#include <sprl/emmc.h>
#endif

extern const struct sprl_app_tag sprl_app_tag;

static int cmd_info(const struct shell *sh, size_t argc, char **argv)
{
	/* Volatile: the tag is sealed after the link, so its initializer (0/0) is not its value. */
	const volatile struct sprl_app_tag *tag = &sprl_app_tag;
	struct sprl_handoff h;
	bool valid = sprl_handoff_read(&h);

	shell_print(sh, "build: zephyr %s %s", KERNEL_VERSION_STRING, CONFIG_BOARD_TARGET);
	shell_print(sh, "tag: crc32 0x%08x size %u", tag->crc32, tag->image_size);
	shell_print(sh, "reset: 0x%08x", sprl_reset_reason());
	shell_print(sh, "gpregret2: 0x%02x", sprl_gpregret2_get());
	shell_print(sh, "handoff: %s request=%u slot=0x%08x boot_reason=0x%08x boot_count=%u",
		    valid ? "valid" : "empty", h.request, h.image_slot, h.boot_reason,
		    h.boot_count);
	shell_print(sh, "uptime: %lld ms", k_uptime_get());
	return 0;
}

static void thread_row(const struct k_thread *cthread, void *user_data)
{
	struct k_thread *t = (struct k_thread *)cthread;
	const struct shell *sh = user_data;
	const char *name = k_thread_name_get(t);
	char state[32];
	size_t unused = 0;
	size_t size = t->stack_info.size;
	int err = k_thread_stack_space_get(t, &unused);

	shell_print(sh, "%c%-20s %4d %-12s %5zu %5zu%s", t == k_current_get() ? '*' : ' ',
		    name ? name : "NA", k_thread_priority_get(t),
		    k_thread_state_str(t, state, sizeof(state)), size, err ? 0 : size - unused,
		    err ? " ?" : "");
}

/* Read-only replacement for Zephyr's `kernel thread` shell, whose suspend/kill (and the
 * kernel shell's reboot) could stop the kit's input or end thread (D-037).
 */
static int cmd_threads(const struct shell *sh, size_t argc, char **argv)
{
	shell_print(sh, " %-20s %4s %-12s %5s %5s", "thread", "prio", "state", "stack", "used");
	k_thread_foreach_unlocked(thread_row, (void *)sh);
	return 0;
}

#ifdef CONFIG_SPRL_EMMC
/* Single-caller driver (sprl/emmc.h): don't peek while the app itself uses the eMMC. */
static int cmd_emmc_peek(const struct shell *sh, size_t argc, char **argv)
{
	static uint32_t blocks;
	static uint8_t blk[SPRL_EMMC_BLOCK];
	char *end;
	unsigned long lba = strtoul(argv[1], &end, 0);
	int err;

	if (*argv[1] == '\0' || *end != '\0' || *argv[1] == '-') {
		shell_error(sh, "bad lba: %s", argv[1]);
		return -EINVAL;
	}
	if (blocks == 0 && (err = sprl_emmc_init(&blocks)) != 0) {
		blocks = 0;
		shell_error(sh, "emmc init: %d", err);
		return err;
	}
	if (lba >= blocks) {
		shell_error(sh, "lba %lu out of range (%u blocks)", lba, blocks);
		return -EINVAL;
	}
	err = sprl_emmc_read(lba, blk, 1);
	if (err) {
		shell_error(sh, "emmc read %lu: %d", lba, err);
		return err;
	}
	shell_hexdump(sh, blk, sizeof(blk));
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sprl_emmc_cmds,
	SHELL_CMD_ARG(peek, NULL, "<lba>: hex dump of one 512 B block (read-only)",
		      cmd_emmc_peek, 2, 0),
	SHELL_SUBCMD_SET_END);
#endif

SHELL_STATIC_SUBCMD_SET_CREATE(sprl_cmds,
	SHELL_CMD(info, NULL, "build, app tag, reset reason, handoff, uptime", cmd_info),
	SHELL_CMD(threads, NULL, "threads: priority, state, stack size and peak use", cmd_threads),
#ifdef CONFIG_SPRL_EMMC
	SHELL_CMD(emmc, &sprl_emmc_cmds, "eMMC (read-only)", NULL),
#endif
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(sprl, &sprl_cmds, "sp-1ral debug kit", NULL);
