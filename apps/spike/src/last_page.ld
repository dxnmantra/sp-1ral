/* SPDX-License-Identifier: Apache-2.0 */
/* T1 tail marker (R3-03): its own page-aligned output section, the last ROM section before
 * Zephyr's .last_section (SECTIONS snippets come after the .data/DTCM load images in the
 * cortex_m linker.ld). The 4 KB struct is page-aligned, so the page holds nothing else.
 */
SECTION_PROLOGUE(.spike_last_page,,)
{
	KEEP(*(.spike_last_page))
} GROUP_LINK_IN(ROMABLE_REGION)
