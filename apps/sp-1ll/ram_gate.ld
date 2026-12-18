/* SPDX-License-Identifier: Apache-2.0 */
/* The static RAM gate: the link fails if sp-1ll's static RAM grows past 242 KiB. */
ASSERT(_image_ram_end - _image_ram_start <= 242 * 1024, "sp-1ll: static RAM over 242 KiB")
