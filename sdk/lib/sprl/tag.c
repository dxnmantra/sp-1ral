/*
 * SDK app tag (CONTRACTS §3a, D-025). tag.ld places it at image offset 0x100; the
 * post-build step (sdk/lib/sprl/CMakeLists.txt -> tools/sprl_pack.py seal) fills in
 * image_size and crc32 in zephyr.bin/.hex/.elf.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <sprl/abi.h>

__attribute__((section(".sprl_tag"), used)) const struct sprl_app_tag sprl_app_tag = {
	.magic = SPRL_TAG_MAGIC,
	.abi = SPRL_ABI,
	.size = sizeof(struct sprl_app_tag),
};
