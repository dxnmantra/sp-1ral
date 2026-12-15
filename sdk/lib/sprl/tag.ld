/* SPDX-License-Identifier: Apache-2.0 */
/* SDK app tag (CONTRACTS §3a): ROM_START, after the vector table (sort key 0x1vectors),
 * so at image offset 0x100 on the nRF52840 (16 + 48 vectors). tools/sprl_pack.py seal
 * fails the build if it lands anywhere else.
 */
KEEP(*(.sprl_tag))
