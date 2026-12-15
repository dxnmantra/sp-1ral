/* SPDX-License-Identifier: Apache-2.0 */
/* T1: a whole marker page right after the vector table (ROM_START, after the vectors'
 * SORT_KEY 0x0vectors). Lands at 0x21000.
 */
. = ALIGN(4096);
KEEP(*(.spike_first_page))
