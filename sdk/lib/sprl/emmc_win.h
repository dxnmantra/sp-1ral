/* Internal (emmc.c, emmc_win.c, sim/emmc_sim.c): n blocks at lba lie inside one write window.
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

bool z_sprl_emmc_write_allowed(uint32_t lba, uint32_t n);
